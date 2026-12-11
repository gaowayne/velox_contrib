/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "velox/common/caching/SsdEvictionLog.h"

#include <folly/portability/SysUio.h>
#include <cstddef>
#include <limits>
#include <new>

#include "velox/common/base/BitUtil.h"
#include "velox/common/base/Crc.h"
#include "velox/common/file/LocalFile.h"

namespace facebook::velox::cache {
namespace {
constexpr uint64_t kMagic = 0x56454c4f58454c32ULL; // VELOXEL2

struct Header {
  uint64_t magic{kMagic};
  SsdEvictionLog::Epoch checkpoint{};
  uint64_t sequence{0};
  int32_t shardId{0};
  int32_t maxRegions{0};
};
static_assert(sizeof(Header) == 40);
} // namespace

struct SsdEvictionLog::Page {
  Header header;
  std::array<uint8_t, kPageSize - sizeof(Header) - sizeof(uint32_t)> bitmap{};
  uint32_t checksum{0};

  // Alignment is an I/O buffer requirement, not part of the serialized type.
  static void* operator new(size_t size) {
    return ::operator new(size, std::align_val_t{kPageSize});
  }
  static void operator delete(void* ptr) noexcept {
    ::operator delete(ptr, std::align_val_t{kPageSize});
  }

  uint32_t computeChecksum() const {
    static_assert(sizeof(Page) == kPageSize);
    static_assert(offsetof(Page, checksum) == kPageSize - sizeof(checksum));
    bits::Crc32 crc;
    crc.process_bytes(this, offsetof(Page, checksum));
    return crc.checksum();
  }
};

SsdEvictionLog::SsdEvictionLog(
    WriteFile& file,
    int32_t shardId,
    int32_t maxRegions,
    bool allowAtomic)
    : file_(file),
      local_(dynamic_cast<LocalWriteFile*>(&file)),
      shardId_(shardId),
      maxRegions_(maxRegions),
      atomic_(
          allowAtomic && local_ && local_->tryEnableAtomicWrites(kPageSize)),
      current_(std::make_unique<Page>()) {
  VELOX_CHECK_GE(maxRegions, 0);
  VELOX_USER_CHECK_LE(
      maxRegions,
      current_->bitmap.size() * 8,
      "Too many regions for SSD eviction log");
}

SsdEvictionLog::~SsdEvictionLog() = default;

void SsdEvictionLog::initializeEmpty() {
  file_.truncate(2 * kPageSize);
  file_.flush();
  current_ = std::make_unique<Page>();
  current_->header.shardId = shardId_;
  current_->header.maxRegions = maxRegions_;
  uncertain_ = false;
  for (int slot = 0; slot < 2; ++slot) {
    publish(std::make_unique<Page>(*current_), slot, /*initializing=*/true);
  }
}

void SsdEvictionLog::recover(ReadFile& file, const Epoch& checkpoint) {
  uncertain_ = true;
  VELOX_CHECK_EQ(
      file.size(), 2 * kPageSize, "Missing or truncated SSD eviction log");
  std::unique_ptr<Page> newest;
  int newestSlot = 0;
  for (int slot = 0; slot < 2; ++slot) {
    auto page = std::make_unique<Page>();
    file.pread(slot * kPageSize, kPageSize, page.get());
    // An invalid slot could be either an interrupted software write or a
    // damaged, previously acknowledged page. Never resurrect older mappings.
    VELOX_CHECK(
        page->header.magic == kMagic && page->header.shardId == shardId_ &&
            page->header.maxRegions == maxRegions_ &&
            page->header.sequence != 0 &&
            page->checksum == page->computeChecksum(),
        "Invalid SSD eviction log slot {}",
        slot);
    if (newest) {
      VELOX_CHECK_NE(
          newest->header.sequence,
          page->header.sequence,
          "Ambiguous eviction log");
    }
    if (!newest || page->header.sequence > newest->header.sequence) {
      newest = std::move(page);
      newestSlot = slot;
    }
  }
  VELOX_CHECK(
      newest->header.checkpoint == checkpoint,
      "SSD eviction log/checkpoint mismatch");
  // A process restart can see writes in the kernel cache that the previous
  // process never synced. Do not authorize reuse until these are durable.
  if (atomic_) {
    // Negotiate on the actual inode and extent without changing any bytes.
    // Unsupported is safe here; after recovery it must fail the eviction.
    atomic_ = local_->tryWriteAtomicDurable(
        {newest.get(), kPageSize}, newestSlot * kPageSize);
  }
  file_.flush();
  current_ = std::move(newest);
  slot_ = newestSlot;
  uncertain_ = false;
}

void SsdEvictionLog::publish(
    std::unique_ptr<Page> next,
    int slot,
    bool initializing) {
  VELOX_CHECK(
      !uncertain_, "SSD eviction log needs recovery after a failed commit");
  VELOX_CHECK_NE(
      current_->header.sequence, std::numeric_limits<uint64_t>::max());
  next->header.sequence = current_->header.sequence + 1;
  next->checksum = next->computeChecksum();
  const iovec buffer{next.get(), kPageSize};
  const int64_t offset = slot * kPageSize;
  uncertain_ = true;
  if (atomic_ && !local_->tryWriteAtomicDurable(buffer, offset)) {
    VELOX_CHECK(
        initializing, "Atomic eviction log writes are no longer supported");
    // No checkpoint can reference either slot during initializeEmpty().
    atomic_ = false;
  }
  if (!atomic_) {
    file_.write({buffer}, offset, kPageSize);
    file_.flush();
  }
  current_ = std::move(next);
  slot_ = slot;
  uncertain_ = false;
}

void SsdEvictionLog::checkpoint(const Epoch& checkpoint) {
  VELOX_CHECK_NE(current_->header.sequence, 0);
  auto next = std::make_unique<Page>();
  next->header = current_->header;
  next->header.checkpoint = checkpoint;
  publish(std::move(next), nextSlot());
}

void SsdEvictionLog::invalidate(const std::vector<int32_t>& regions) {
  VELOX_CHECK_NE(current_->header.sequence, 0);
  VELOX_CHECK(
      !uncertain_, "SSD eviction log needs recovery after a failed commit");
  std::unique_ptr<Page> next;
  for (auto region : regions) {
    if (!contains(region)) {
      if (!next) {
        next = std::make_unique<Page>(*current_);
      }
      bits::setBit(next->bitmap.data(), region);
    }
  }
  if (next) {
    publish(std::move(next), nextSlot());
  }
}

bool SsdEvictionLog::contains(int32_t region) const {
  VELOX_CHECK_GE(region, 0);
  VELOX_CHECK_LT(region, maxRegions_);
  return bits::isBitSet(current_->bitmap.data(), region);
}
} // namespace facebook::velox::cache

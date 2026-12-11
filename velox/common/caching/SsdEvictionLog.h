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
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace facebook::velox {
class LocalWriteFile;
class ReadFile;
class WriteFile;

namespace cache {

/// Durable cumulative invalidations for one SSD shard. All calls are
/// serialized by SsdFile. Both I/O modes use the same two-slot disk format.
class SsdEvictionLog {
 public:
  using Epoch = std::array<uint64_t, 2>;
  static constexpr uint32_t kPageSize = 16 << 10;

  SsdEvictionLog(
      WriteFile& file,
      int32_t shardId,
      int32_t maxRegions,
      bool allowAtomic);
  ~SsdEvictionLog();

  /// Initializes both slots. Only legal after durably retiring the checkpoint.
  void initializeEmpty();
  void recover(ReadFile& file, const Epoch& checkpoint);

  /// Called only after the new checkpoint and referenced data are durable.
  void checkpoint(const Epoch& checkpoint);
  void invalidate(const std::vector<int32_t>& regions);
  bool contains(int32_t region) const;
  bool usesAtomicWrites() const {
    return atomic_;
  }

 private:
  struct Page;
  void publish(std::unique_ptr<Page> next, int slot, bool initializing = false);
  int nextSlot() const {
    return atomic_ ? slot_ : 1 - slot_;
  }

  WriteFile& file_;
  LocalWriteFile* const local_;
  const int32_t shardId_;
  const int32_t maxRegions_;
  bool atomic_;
  std::unique_ptr<Page> current_;
  int slot_{0};
  bool uncertain_{false};
};

} // namespace cache
} // namespace facebook::velox

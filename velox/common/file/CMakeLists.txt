# Copyright (c) Facebook, Inc. and its affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# for generated headers
include_directories(.)
velox_add_library(
  velox_file
  File.cpp
  FileInputStream.cpp
  FileIoContext.cpp
  FileIoTracer.cpp
  FileSystems.cpp
  FileUtils.cpp
  IoUringReader.cpp
  LocalFile.cpp
  HEADERS
  File.h
  FileInputStream.h
  FileIoContext.h
  FileIoTracer.h
  FileSystems.h
  FileUtils.h
  IoUringReader.h
  LocalFile.h
  PlainUserNameTokenProvider.h
  Region.h
  TokenProvider.h
)
velox_link_libraries(
  velox_file
  PUBLIC velox_exception Folly::folly
  PRIVATE velox_buffer velox_common_base velox_memory fmt::fmt glog::glog
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  include(CheckCXXSourceCompiles)
  check_cxx_source_compiles(
    [[
    #include <fcntl.h>
    #include <linux/fs.h>
    #include <sys/stat.h>
    #include <sys/uio.h>
    int main() {
      struct statx st {};
      struct iovec v {};
      if (statx(0, "", AT_EMPTY_PATH, STATX_WRITE_ATOMIC | STATX_DIOALIGN, &st) ||
          !(st.stx_attributes & STATX_ATTR_WRITE_ATOMIC) || !st.stx_atomic_write_unit_min ||
          !st.stx_atomic_write_unit_max || !st.stx_atomic_write_segments_max ||
          !st.stx_dio_mem_align || !st.stx_dio_offset_align) {
        return 1;
      }
      return pwritev2(0, &v, 1, 0, RWF_ATOMIC | RWF_SYNC) < 0;
    }
    ]]
    VELOX_HAVE_LINUX_ATOMIC_WRITE
  )
  if(VELOX_HAVE_LINUX_ATOMIC_WRITE)
    velox_compile_definitions(velox_file PRIVATE VELOX_HAVE_LINUX_ATOMIC_WRITE=1)
  endif()
endif()

if(${VELOX_BUILD_TESTING} OR ${VELOX_BUILD_TEST_UTILS})
  add_subdirectory(tests)
endif()

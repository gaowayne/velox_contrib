SSD eviction log: format and verification
=========================================

A recovered SSD cache entry may be missing, but must never point to a different
entry's bytes. Before reusing a region, the shard durably publishes the union
of all regions evicted since the checkpoint. This also applies to TTL reclamation
and explicit cache clears. Payload writes are unchanged.

The eviction log has two aligned 16 KiB slots. Each carries a format marker,
shard and capacity, a checkpoint nonce, a sequence number, a region bitmap and
a CRC covering the whole record except the CRC itself. On a capable local
Linux file, the writer sets ``O_DIRECT`` on the log fd and updates the active
slot with one ``pwritev2(RWF_ATOMIC | RWF_SYNC)``. Otherwise it writes the
inactive slot and waits for the file backend's ``flush`` (``fsync`` locally).
The operator can disable hardware negotiation using
``--velox_ssd_atomic_eviction_log=false`` without changing the format.
This option is independent of the SSD payload direct-I/O option.
Negotiation checks the actual log fd, not the data directory. If the syscall
reports ``ENOSYS`` or ``EOPNOTSUPP`` during initialization, the writer can
select the software protocol before authorizing any reuse. During warm
startup it probes with the already verified bytes, not a new invalidation.
A short write, I/O error, or unexpected rejection during an eviction never
falls back to an ordinary overwrite of the active slot.

No region is released on a failed or short write or a failed sync. Recovery
checks both slots, chooses the highest sequence and requires its nonce to match
the checkpoint. It also syncs the observed log before allowing reuse: after a
process-only crash the new bytes may still be in the kernel's cache. An
unverifiable slot could be either an interrupted write or a damaged previously
acknowledged invalidation; in that case the shard retires the checkpoint and
starts cold rather than guessing. A new checkpoint is synced *before* publishing
its empty bitmap. A cut between those steps may cost a warm start, not a wrong hit.

Migration
---------

The data file itself is named ``<configured prefix><shard>.v2``. Its
``.cpt`` and ``.log`` sidecars are in that same namespace. The first run after
upgrade starts cold; rolling back will not interpret a bitmap as legacy region
IDs or overwrite v2 data. Allow space for both namespaces. Old files are not
removed automatically: retire a known obsolete prefix only after all of its
writers are stopped. Use a single writer per shard and a dedicated cache directory.

1. Build on a Linux development machine
---------------------------------------

From the Velox checkout, use the normal dependency setup for your distribution
(see the repository README) if not already installed. With the default grouped
test build:

.. code-block:: bash

   make release NUM_THREADS=4 TARGETS=velox_cache_test_group0
   bin="$PWD/_build/release/velox/common/caching/tests/velox_cache_test_group0"
   "$bin" --gtest_list_tests
   grep VELOX_HAVE_LINUX_ATOMIC_WRITE _build/release/CMakeCache.txt

The build probe checks the userspace headers, ``statx`` members and linkable
``pwritev2``. A positive result is not proof of kernel or device support. Old
headers may legitimately build only the software path. With grouping disabled,
the corresponding targets are ``velox_cache_test_SsdFileTest`` and
``velox_cache_test_AsyncDataCacheTest``.

2. Exercise recovery and failure handling, without special hardware
-------------------------------------------------------------------

.. code-block:: bash

   "$bin" --gtest_filter='SsdFileTest.recoverAfterMultipleEvictionBatches:SsdFileTest.dualSlotEvictionLog:SsdFileTest.evictlogFileErrorInjection:SsdFileTest.untrustedEvictionLogStartsCold:SsdFileTest.cannotRetireUncertainCheckpoint'
   "$bin" --gtest_filter='SsdFileTest.*:*AsyncDataCacheTest.shutdown/*'

The regression overwrites the first evicted region, evicts a second region,
and reopens the *previous* checkpoint. Both evicted keys must miss and an
unaffected key must still hit. Other cases inject a short write, a write error
and a sync error, and exercise missing, torn and wrong-checkpoint logs. The
explicit atomic-mount test is skipped when its environment variable is unset.

3. Verify real Linux atomic I/O, not merely a successful fallback
------------------------------------------------------------------

Use an existing, writable scratch directory on the intended filesystem. Do
not point the test at a raw device, format a disk, or run it on production data.

.. code-block:: bash

   export VELOX_TEST_ATOMIC_WRITE_DIR=/mnt/test-nvme/velox-scratch
   findmnt -T "$VELOX_TEST_ATOMIC_WRITE_DIR"
   trace=$(mktemp)
   strace -f -yy -e trace=statx,fcntl,pwritev,pwritev2,fsync -o "$trace" \
     "$bin" --gtest_filter=SsdFileTest.atomicEvictionLogOnRequestedMount
   grep -E 'STATX_WRITE_ATOMIC|F_SETFL|pwritev|fsync' "$trace"

The test uses a newly created temporary log on **that mount**, switches from
software to atomic and back across reopens, and checks cumulative invalidations.
When the directory is explicitly supplied, an unavailable 16 KiB capability
is a **test failure**, not a skip. Look for an ``O_DIRECT`` transition and a
single iovec of length 16384, naturally aligned offset, ``RWF_ATOMIC`` and
``RWF_SYNC``, and a return of 16384. In the software phase a slot update must
show ``pwritev`` followed by a successful ``fsync`` on the same log file.
Older strace releases may print a numeric flag. Linux 6.11
introduced the flag; kernel version or mount type alone cannot establish
support for this inode and size. XFS can implement some atomic writes using
COW; syscall evidence alone does not establish hardware offload.

4. Repeat the stale-key check across separate processes or a lab reboot
-----------------------------------------------------------------------

Use a new empty directory on persistent test storage. The optional phases
leave its files intact and do not call a clean-shutdown checkpoint.

.. code-block:: bash

   export VELOX_TEST_EVICTION_DIR="$(mktemp -d "$VELOX_TEST_ATOMIC_WRITE_DIR/recovery.XXXXXX")"
   printf 'Save this exact directory for recovery: %s\n' "$VELOX_TEST_EVICTION_DIR"
   VELOX_TEST_EVICTION_PHASE=prepare "$bin" --gtest_filter=SsdFileTest.recoverAfterMultipleEvictionBatches
   VELOX_TEST_EVICTION_PHASE=recover "$bin" --gtest_filter=SsdFileTest.recoverAfterMultipleEvictionBatches

For a reboot, run only ``prepare``, then restore the same directory variable
and binary path and run ``recover`` after the machine returns. Preparation
syncs the replacement payload while leaving the old checkpoint in place. A
cold-start-only implementation fails the unaffected-key assertion. A reboot
after a completed commit tests acknowledged durability; it is **not** a cut
in the middle of an outstanding write. Test in-flight power loss separately
with a dedicated power-failure rig; killing a process is not equivalent to a
device losing power.

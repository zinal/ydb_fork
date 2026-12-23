# FileSet PDisk: remarks from the additional review

| | |
|---|---|
| Reviewed document | `ydb/core/blobstorage/pdisk/fileset-pdisk-spec.md`, revision 3 |
| Reviewed commit | `da2e1edaf4b` on branch `cursor/fileset-pdisk-spec-cdcb` |
| Code studied | `ydb_fork`, commit `816105563049e2e59be9d2db34d613e106dda27a`, which is the parent of the reviewed commit |
| Scope | Correctness of the specification, and performance, including whether `O_DSYNC` can replace `O_SYNC` |
| Status | Open. No specification text has been changed by this review. |

The earlier reviews closed their own blocking issues. This review found further gaps. Items marked **blocking** must be resolved in the specification, the development plan, and the test plan before implementation starts. Items marked **performance** are candidates: the specification should decide them, or record the measurement that will decide them. It should not adopt an unmeasured change as a default.

No new hardware benchmark was run for this review. Performance numbers below are taken from Appendix B of the specification, or are stated as unmeasured.

## Blocking remarks

### R1. A waiting reservation can be granted below the new colour boundary after the pool shrinks

**Problem.** Section 8.2, step 1, rechecks a waiting reservation only against the table in section 6.2: the request fits if `P − used − chunks ahead − its own chunks` is at least the READY floor of its class. Section 6.4, admission step 1, also applies today's checks: colour, `RefuseAtColor`, personal quota, static reserve, and `GetAllocationHeadroom()`. Those checks are not repeated when the pool shrinks.

The colour boundaries grow with the pool. `MakeChunkLimits()` in `ydb/core/blobstorage/pdisk/blobstorage_pdisk_color_limits.h` sets PRE_ORANGE to `max(cyan * 50 / 1000, 12)` when the tight floors are on. A request admitted while the pool was large can therefore be granted after the pool has shrunk, even though the same request would now be refused.

**Evidence.** The model in `/tmp/fsexp/sim3.py`, which Appendix B.11 says implements sections 6.2, 6.4, 8.1 and 8.2, was run with this state:

| Parameter | Value |
|---|---|
| Pool before | 768 chunks |
| Chunks in use | 491 |
| READY | 13 |
| Waiting user request | 1 chunk |
| Pool after shrink | 510 chunks |
| New PRE_ORANGE | 25 |
| Free chunks after the grant | 18 |
| Model result | `OK` |

18 free chunks is not above PRE_ORANGE 25. The grant violates the rule that an ordinary user write must leave the pool above PRE_ORANGE.

**Change required.**

- In section 8.2, step 1, recheck every waiting reservation against the new pool with the same checks as admission: colour, `RefuseAtColor`, personal quota, static reserve, and allocation headroom, counting the charges of the requests ahead of it.
- Refuse a request that no longer passes, and return its charge.
- Add a unit test for this case, and make the model in Appendix B.11 apply the same recheck.
- Update U9 and U14 so they cover a shrink that raises a colour boundary above a request that was already waiting.

### R2. A fixed log pool does not by itself guarantee a restart

**Problem.** Phase 2 requires: "A PDisk restarts with any number of used log chunks from 0 to `L`". Section 7 sizes the pool so that it stays GREEN at the cut threshold plus one. That is not the same as a restart.

After `Keeper.Reset()`, `TPDisk::InitCommonLogger()` in `ydb/core/blobstorage/pdisk/blobstorage_pdisk_impl_log.cpp` can need another log chunk:

- if the recovered position is at or past the usable end of the current log chunk, it calls `AllocateLogChunks(1, ...)` and switches to a new chunk;
- `LogNonceJump()` then calls `PreallocateLogChunks()`, which can need a further chunk if the current chunk has no room for the nonce-jump record.

`AllocateLogChunks()` takes that chunk from the log free list and refuses the allocation when the log colour is BLACK. If every log chunk is already in use, the restart fails even though `Reset()` accepted the used count.

U13 tests `Reset()` with 0 to `L` used log chunks. It does not test `InitCommonLogger()` at the end of the last usable chunk.

**Change required.**

- Reserve log chunks that normal operation cannot consume, and that restart can use for the chunk switch and the nonce jump. State how many, and why that number covers both steps.
- State the highest log occupancy that normal writes may reach, so the reserve remains.
- Add an integration test that restarts a FileSet PDisk with the log at that occupancy, including a recovered position at the end of the current chunk.
- Keep the existing `Reset()` test. It does not replace the restart test.

### R3. Formatting can lose the only copy of distconf metadata

**Problem.** Section 11.4 says that between the unfinished format record and the metadata write, the metadata exists only in memory, "exactly as on a block device today". A crash there loses this disk's copy, and the specification relies on distconf keeping copies on other disks.

The target deployment puts several PDisks on one filesystem, and a small cluster may format more than one of them close together. Copies on other disks of the same filesystem are not an independent failure domain. The specification does not say what happens if this disk holds the only remaining copy.

There is a second gap in the current code. `WriteDiskFormat()` in `ydb/core/blobstorage/pdisk/blobstorage_pdisk_impl.cpp` calls `WriteMetadataSync()` and ignores a `false` result. `WriteMetadataSync()` in `blobstorage_pdisk_impl_metadata.cpp` returns `false` when there are not enough metadata slots. Formatting can therefore finish without the metadata that was read before the format.

**Change required.**

- Before any destructive format step, check that the metadata fits in the configured `metadata` file.
- Keep the previous metadata readable until the new copy is durable. Do not delete or overwrite the only copy as part of resizing `metadata`.
- Treat a failed metadata write as a failed format. Do not write the final format record.
- Add this case to I7 and DR2: a crash during format, and a metadata record that does not fit, both leave the previous metadata readable.
- If the design still depends on copies on other disks, state the minimum number of independent copies and what the operator must do when that minimum is not met.

### R4. The library sync helpers treat some failures as success

**Problem.** FileSet hands a chunk to a VDisk only after the file and the directory are durable. `TFileHandle::Flush()` and `FlushData()` in `util/system/file.cpp` return success for `EROFS` and `EINVAL`, as well as for a real success. A failed `fsync` or `fdatasync` of that kind would look like a durable file.

Section 12.2 already says that a failed `fsync` puts the PDisk into the error state. The specification does not say that FileSet must not use these helpers, or that `IFilesystemOps` must return the real error.

**Change required.**

- Require a sync interface that returns the errno of `fsync`, `fdatasync`, and the directory sync. `EROFS`, `EINVAL`, `EIO`, `ENOSPC`, and `EDQUOT` are failures.
- State that a chunk becomes READY only after both syncs succeed.
- Add a unit test in which the test double fails the file sync and the directory sync with each of those errors, and the chunk is not handed out.

### R5. The space broker assumes one chunk size per filesystem

**Problem.** Section 8.1 divides free bytes by one chunk size `C`. Section 11.2 lets each PDisk set `PhysicalChunkSize`. Two FileSet PDisks on one filesystem can therefore have different chunk sizes. A budget computed in chunks of one size cannot be shared correctly with a PDisk that uses another size.

**Change required.** Choose one rule for v1 and write it into sections 8.1 and 11.2:

- either all FileSet PDisks on one filesystem use the same chunk size, and a mismatch is an open error;
- or the broker shares the budget in bytes and each PDisk converts its own share with its own chunk size, rounding down.

Add a test for the rejected or converted case.

## Performance remarks

### R6. `O_DSYNC` was compared only by device-write counts

**What the specification already says.** Section 5.4 keeps `O_DIRECT | O_SYNC` and notes that `O_DSYNC` gave the same device-write and flush counts within 0.1. Appendix B.3 measured 4,096 sequential 4 KiB writes into one 32 MiB file on loopback ext4 and XFS. It did not measure latency, CPU, or a real SSD.

**What the code does today.** The Linux backend opens the path with `OpenExisting | RdWr | DirectAligned | Sync` in `ydb/library/pdisk_io/aio_linux.cpp`. On Linux, `Sync` is `O_SYNC` (`util/system/file.cpp`). `O_DIRECT` alone does not make a write durable.

`O_SYNC` waits until data and all file metadata are stable. `O_DSYNC` waits until data and only the metadata needed to read that data again are stable. For a FileSet file that is already allocated and does not change size, the extra metadata that `O_SYNC` waits for may be unnecessary. That is a hypothesis, not a result: the loopback counts do not show it, and a device with FUA may behave differently.

**`FlushAsync` is not a substitute.** `TRealBlockDevice::FlushAsync()` submits a zero-length read. The completion path treats a zero-size read as an ordering barrier. It does not call `fsync` or `fdatasync`. Removing `O_SYNC` and relying on the existing `FlushAsync` would acknowledge writes that are not durable.

**Change required.**

- Keep `O_SYNC` as the v1 default until a measurement on the target devices says otherwise.
- Add `O_DSYNC` as an explicit candidate for writes to files that are already allocated and do not change size: user chunks, the preallocated `log`, and formatted metadata.
- Keep `O_SYNC` for formatting, and keep the explicit `fsync` of a newly created chunk and of the directory.
- Keep `O_SYNC` for shred until a separate measurement shows that `O_DSYNC` writes both overwrite passes. Appendix B.12 showed that a weaker sync can leave one pass unwritten.
- Do not describe `FlushAsync` as a durability barrier.
- Add the measurement to the test plan: `O_SYNC` against `O_DSYNC`, with p50, p99, and p99.9, on ext4 and XFS, for 4 KiB, 64 KiB, 256 KiB, and 1 MiB writes, at queue depths 1, 4, and 16. Record whether the device supports FUA. A power-loss test is required before `O_DSYNC` can become the default.

### R7. The first write into a newly allocated chunk is more expensive

**Evidence already in the specification.** Appendix B.3, 4 KiB `O_SYNC` writes:

| Filesystem | File state | KiB written per write | Flushes per write |
|---|---|---|---|
| ext4 | `fallocate` only | 16.0 | 2.0 |
| ext4 | already written | 4.1 | 1.0 |
| XFS | `fallocate` only | 5.5 | 2.0 |
| XFS | already written | 4.0 | 1.0 |

Section 16 lists zeroing data chunks in advance as a later improvement. For the target case, low load and stable latency, this cost falls on the first writes of every new chunk, including the log-like small writes of a VDisk.

**Change required.** Compare three strategies and record the result before v1 defaults are frozen:

- `fallocate` only, as specified now;
- `fallocate` and a full zero fill before the chunk becomes READY;
- zero fill of part of the READY pool while the PDisk is idle.

Report first-write latency and the extra bytes written. A latency gain that doubles the bytes written to the SSD may be the wrong default for a small production disk. Do not make zero fill the default without that comparison.

### R8. Chunk creation can be batched further

**Problem.** Section 6.3 syncs each new file, then syncs the `data` directory once per batch. Appendix B.7 says that creating, allocating, and syncing one 8 MiB file cost 1 to 2 device writes and 2 flushes. The specification does not say how many files may be created at once, or whether their `fsync` calls may overlap.

**Change required.** Allow a bounded number of chunk files to be allocated and synced in parallel, with one directory sync after the batch. A chunk becomes READY only after its own file sync and the directory sync of its batch have both succeeded. Add a performance test for batch sizes 1, 4, 8, and 16. Keep the crash tests: a power loss during the batch must not hand out a chunk whose file or directory entry is not durable.

### R9. Opening a chunk file in `Submit()` can stall the whole PDisk

**Problem.** Section 5.5 opens a missing chunk file in `Submit()`, on the device submit thread. On `EMFILE` or `ENFILE` it closes idle descriptors and retries for up to 1 second. The current submit path in `ydb/core/blobstorage/pdisk/blobstorage_pdisk_blockdevice_async.cpp` submits operations from that thread. A slow open, or a one-second retry, delays every later operation of that PDisk, including log writes.

**Change required.**

- Open descriptors of READY chunks before they are handed out, where the descriptor limit allows it.
- Perform a cache miss that needs a filesystem open on `TFileSetOps`, not on the submit thread, unless the open is known to be immediate.
- Do not retry `EMFILE` for up to 1 second on the submit thread.
- Preserve the existing completion order and the flush barrier.
- Add a test in which descriptor-cache misses run together with log writes, and the log-write latency stays within the limit chosen for L1.

### R10. Group commit and io_uring are later work

PDisk already batches log writes in `ProcessLogWriteQueue()` and flushes the batch once. The specification should say that v1 keeps this path, with the FileSet file mapping underneath it.

Writing without `O_SYNC` and then calling `fdatasync` once per batch can reduce flushes, but it changes the durability protocol. It needs a record of every dirty file, a rule for the order of data and log acknowledgements, and a defined result when `fdatasync` fails. An io_uring backend with registered files is a separate change to `ydb/library/pdisk_io`.

**Change required.** List both as later improvements. Do not put them in the v1 development plan, except for a measurement of the current log batch on FileSet.

## Test-plan additions

Add these to Part 3. They do not replace the existing cases.

| ID | Test |
|---|---|
| U16 | After a pool shrink, a waiting reservation is rechecked against the new colour, quota, and headroom. The case in R1 is refused |
| U17 | File and directory sync failures, including `EROFS` and `EINVAL`, do not make a chunk READY |
| I18 | Restart with the log at the highest occupancy allowed by R2, including a recovered position at the end of the current log chunk |
| I19 | Format crash, and metadata that does not fit, leave the previous metadata readable |
| L7 | `O_SYNC` against `O_DSYNC` |
| L8 | First write after `fallocate` against a pre-zeroed chunk |
| L9 | Chunk creation with batch sizes 1, 4, 8, and 16 |
| L10 | Descriptor-cache misses together with log writes |
| L11 | Three PDisks writing on one filesystem |
| L12 | Latency while the periodic file check and `FIEMAP` run |
| L13 | CPU, memory, and disk writes while the cluster is idle |
| L14 | Power loss for each sync mode that the specification allows |

The measurement matrix for L7 to L11: ext4 and XFS; the filesystems filled to about 20 %, 90 %, and 98 %; one PDisk and three PDisks. Report p50, p95, p99, p99.9, CPU per operation, device writes, flushes, and reservation latency. For the target deployment, p99 at low load matters more than peak throughput.

Real SATA and NVMe devices are required before a sync mode or a zero-fill strategy becomes the default. If those devices are not available in the current environment, the specification must say that the default stays `O_SYNC` and `fallocate` without zero fill, and that L7 and L8 remain open.

## What this review does not ask to change

- The directory layout, the separate service files, and one file per user chunk.
- Handing a chunk out only after `fallocate` and a successful sync.
- Deleting a chunk file only after the log record that frees it is durable.
- The separate log pool, the space broker, and reporting a full filesystem as lack of space.
- Keeping block-device PDisks on their current on-disk format.

## Required result

Update `ydb/core/blobstorage/pdisk/fileset-pdisk-spec.md` to revision 4. For each remark R1 to R10, record in a new appendix whether it was accepted, accepted with a different design, or rejected, and point to the sections, work items, and tests that changed. Do not invent measurements. If a performance choice cannot be decided from the evidence already in the document, keep the safer default and leave the choice as an open question with the measurement that would close it.

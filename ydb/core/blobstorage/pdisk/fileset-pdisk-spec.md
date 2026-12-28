# FileSet PDisk: a YDB PDisk stored as a set of files

Technical specification, development plan and test plan.

| | |
|---|---|
| Status | Revision 4, after three independent design reviews, plus implementation clarifications in Appendix F. No code has been written. |
| Code studied | `ydb_fork`, commit `816105563049e2e59be9d2db34d613e106dda27a` (Dec 23, 2026) |
| Audience | Engineers who know YDB BlobStorage |
| What changed after the reviews | [Appendix D](#appendix-d-changes-after-the-reviews) for revisions 2 and 3, [Appendix E](#appendix-e-revision-4-remarks-r1-to-r10) for revision 4, [Appendix F](#appendix-f-small-installations-review) for the small-installations review |

**How to read the claims.** Statements about today's behaviour carry a tag:

- **[code]**: read in the commit above. Appendix A gives the file and symbol.
- **[exp]**: observed in an experiment. Appendix B gives the setup and the numbers. The YDB runs used the released `ydbd` 25.2.1.26, not this commit. The filesystem runs used small loopback images. The quota runs used the original tracker headers of this commit in a stand-alone program. They show behaviour, not production performance. No experiment used a real SATA or NVMe device.
- **[model]**: result of a small simulation of the rules proposed here (Appendix B.11 and B.13). It shows that the rules fit together, not that an implementation is correct.
- **[kernel]**: documented Linux, ext4 or XFS behaviour that was not checked for this document.
- **[unmeasured]**: an expectation, mostly about performance, that nobody has tested yet. Section 18 names the measurement that will decide it.

Everything without a tag in Part 1, sections 4 to 15, is a proposal. **v1** marks what the first production-ready version must have; **later** marks improvements. "FileSet" and all new class, option and counter names are working names.

**Contents**

- [Part 1. Technical specification](#part-1-technical-specification)
- [Part 2. Development plan](#part-2-development-plan)
- [Part 3. Test plan](#part-3-test-plan)
- [Appendix A. Evidence index](#appendix-a-evidence-index)
- [Appendix B. Experiments](#appendix-b-experiments)
- [Appendix C. Sizing arithmetic](#appendix-c-sizing-arithmetic)
- [Appendix D. Changes after the reviews](#appendix-d-changes-after-the-reviews)
- [Appendix E. Revision 4: remarks R1 to R10](#appendix-e-revision-4-remarks-r1-to-r10)
- [Appendix F. Small-installations review](#appendix-f-small-installations-review)

---

# Part 1. Technical specification

## 1. Summary

Today a PDisk is one linear address space on a block device or on one fixed-size file. The proposal adds a third backend: the PDisk path is a **directory**. Service data lives in three fixed-size files that are fully reserved when the disk is formatted. Every user-data chunk is its own file, which exists only while the chunk is needed.

The PDisk keeps its chunk numbering, its log format and its protocol with VDisk. What changes is where bytes land, how free space is counted, and what happens when the filesystem is full.

| # | Decision | Reason |
|---|---|---|
| D1 | One file per user-data chunk; three fixed files for service data (`system`, `metadata`, `log`) | Service data gets a predictable footprint, and user data takes space only when it exists |
| D2 | A chunk is handed to a VDisk only after its file is fully allocated on disk (`fallocate`) and durable (`fsync` of the file and directory) | A later write to the chunk cannot fail with "no space" |
| D3 | A chunk file is deleted only after the log record that frees the chunk is durable | A crash can leave an extra file, never a missing one |
| D4 | The log has its own fixed pool of space, separate from user data | A refused log write puts the VDisk into a terminal error state until it restarts |
| D5 | A full filesystem is reported as "out of space", never as a device error | A device error stops all VDisks of the PDisk and can start self-heal |
| D6 | PDisks of one process that share a filesystem share one space broker, and each reports only its share | Otherwise every PDisk would promise the same free bytes |
| D7 | The PDisk's shared chunk pool is resized at runtime to the space that physically exists | All existing space colours, quotas and reports keep working without a new quota layer |
| D8 | 12 free chunks are kept as real files for compaction and system writes. Ordinary user writes cannot take them, however small the pool becomes | Compaction can still free space after somebody else has filled the filesystem |
| D9 | ext4 and XFS only in v1 | The guarantee in D2 depends on `fallocate` really reserving blocks |
| D10 | Block-device PDisks keep their on-disk format byte for byte and their I/O path. Shared code changes only where section 15.2 says so | Little risk for existing installations |
| D11 | Every write uses `O_DIRECT \| O_SYNC`, and new chunk files are not filled with zeros | These are the safe defaults. `O_DSYNC` and a zero fill could be faster, but nobody has measured them on real SATA or NVMe devices (section 16.1) |
| D12 | Chunk files are opened before a request enters the device queue, never on the submit thread | One slow `open` would otherwise delay every later operation of the PDisk, including log writes |

## 2. Goals, non-goals and requirements

### 2.1 Target deployment

Small, lightly loaded installations with little data, used in production: for example 1 to 9 nodes with 10 to 100 GiB of free filesystem space each, often shared by several PDisks and by other software. Performance may be lower than on a raw device. Reliability may not.

For comparison, the current docs require at least 80 GB per disk, rule out production use below 800 GB, advise against sharing a disk with other processes, and describe files only as an emulation of a block device for tests **[code]**.

### 2.2 Requirements

| ID | Requirement | Version |
|---|---|---|
| R1 | User data is stored in chunk files that are created, reused and deleted according to real allocation | v1 |
| R2 | Service areas are separate, have a size fixed at format time, and do not compete with user data | v1 |
| R3 | Several PDisks can share one filesystem, and their combined logical capacity can exceed its physical size | v1 |
| R4 | When the filesystem is full: no process crash, no PDisk or VDisk error state, no self-heal; reads, deletes, garbage collection, compaction and logging continue | v1 |
| R5 | No acknowledged write is lost because of space exhaustion or a crash at any point of a file operation | v1 |
| R6 | Recovery detects a missing, short or no longer reserved file explicitly | v1 |
| R7 | VDisk, DSProxy and BSC keep their protocol with the PDisk. Everything that changes for them is listed in section 15 | v1 |
| R8 | Block-device PDisks do not change in on-disk format, allocation or I/O path. The changes in shared code are listed in section 15.2 | v1 |
| R9 | Operators can limit user data according to real space and redundancy; a physical backstop protects against a wrong limit | v1: formula, tool and backstop. Later: automatic quotas |
| R10 | Operators can see what limits the space, how much is left, and who uses it | v1 |
| R11 | Files are private to the user that runs `ydbd`; encryption works as today | v1 |
| R12 | Configuration uses the existing `host_configs`; formatting is behind a feature flag that is off by default | v1 |
| R13 | If the filesystem is enlarged, the PDisk uses the new space without a reformat, up to its logical capacity | v1 |

### 2.3 Non-goals

- Reaching raw-device latency or throughput.
- Converting an existing block-device PDisk in place.
- Network, copy-on-write, overlay and FUSE filesystems.
- Using file copies or filesystem snapshots as a backup method.
- Thin-provisioned volumes under the filesystem: `fallocate` cannot reserve space in the pool below **[kernel]**.
- HDD, DDisk pools and non-Linux systems in v1.

## 3. Current state

### 3.1 On-disk layout

| Area | Location | Size |
|---|---|---|
| Format record | Offset 0 | 3 replicas × 32 KiB = 96 KiB |
| SysLog | After the format record | 16 records × sectors per record × 3 replicas × 4 KiB; grows with the chunk count |
| System chunks | Chunk 0, more if needed | Format record and SysLog, rounded up to whole chunks |
| Common log | Any free chunks, linked by next-chunk references at the end of each chunk | Taken from the same free list as user data |
| Metadata (used by distconf) | Chunks taken from the end of the index space | Until 64 MiB is reached |
| User data | All other chunks | |

- `TDiskFormat::Offset()` computes `ChunkSize × chunkIdx + SectorSize × sectorIdx + offset`. The number of chunks is `DiskSize / ChunkSize` and is fixed at format time **[code]**.
- The default chunk holds 128 MiB of user data. Disks below 800 GiB use 32 MiB **[code]**. With sector overhead and 2 MiB alignment the latter takes 34 MiB on disk **[exp]**. `PhysicalChunkSize` sets the on-disk size directly **[code]**.
- Each 4 KiB sector has a hash salted with its logical offset **[code]**. A chunk file placed under the wrong index would therefore be detected.

SysLog size, calculated from `SysLogSectorsPerRecord()`:

| Logical capacity (32 MiB chunks) | Chunks | Format record + SysLog |
|---|---|---|
| 64 GiB | 2,048 | 1.4 MiB |
| 256 GiB | 8,192 | 4.2 MiB |
| 1 TiB | 32,768 | 15.8 MiB |

The system area needs a second chunk from about 67,600 chunks: 2.1 TiB of logical capacity with 32 MiB chunks, or 0.5 TiB with 16 MiB chunks.

### 3.2 Binding to a device or a file

- The I/O backend opens one path with `O_DIRECT | O_SYNC` and takes an exclusive `flock` **[code]**.
- A regular file is treated as a block device. `FormatPDisk` sets its size with `ftruncate`, or uses the existing size. The result is one sparse file of fixed size **[code]**.
- A directory is rejected: "neither file nor block device" **[code]**.
- I found no `fallocate`, hole punching or `statvfs` in the PDisk or its I/O library. Trim is the `BLKDISCARD` ioctl, which regular files do not support, so freed space is never returned to the filesystem **[code]**. After a table was dropped and 90 chunks (about 3 GiB) were freed, the PDisk file still occupied 4 GiB **[exp]**.
- **`FlushAsync` is an ordering barrier, not an `fsync`.** It submits a read of zero bytes, which completes when all operations submitted before it have completed. It never calls `fsync` or `fdatasync`. A completed write is durable only because the descriptor has `O_SYNC` **[code]**.
- One thread submits all reads and writes of a PDisk, in order. The PDisk thread itself waits as soon as more than 32 KiB are queued for that thread **[code]**. Whatever blocks the submit thread therefore stops the whole PDisk, including log writes.
- At startup a zeroed format area, an unfinished format or a valid metadata sector makes the PDisk format itself. Any other unreadable format is an error **[code]**.
- **A crash during formatting loses the metadata that distconf stored on the disk.** The position and the key of the metadata are in the first 96 KiB, and the first format record overwrites them. Until the metadata is written again, it exists only in memory. `WriteDiskFormat()` also ignores the result of `WriteMetadataSync()`, which is `false` if the metadata does not fit, and `PwriteSync()` does not report I/O errors to its caller. A format can therefore finish without the metadata **[code]**.
- If the filesystem does not support `O_DIRECT`, `TRealBlockDevice::Initialize()` repeats `Setup()` forever **[code]**. `ydbd` used 100 % CPU on ramfs until it was killed **[exp]**.

**What happens today when the filesystem fills up.** The libaio backend, the only one the factory creates, has no case for `ENOSPC`, and its default branch aborts the process **[code]**. In the experiment, `ydbd` with a 64 GiB sparse PDisk file on a 1 GiB filesystem aborted with `error# 28 No space left on device`. Both restart attempts failed the same way while the filesystem stayed full. The PDisk could not warn anyone: less than 1 GiB of its 64 GiB had been written, so its own accounting still showed plenty of free space **[exp]**.

### 3.3 Chunk lifecycle

1. A VDisk reserves chunks with `TEvChunkReserve`. A write with `ChunkIdx == 0` also allocates one; the sync log uses this **[code]**.
2. A log record commits the chunk. The PDisk applies commits and deletions only after that record is durable **[code]**.
3. A deleted chunk returns to the free list. If I/O is still in flight, it first waits in quarantine **[code]**.
4. Chunks that were reserved but never committed are released at the next `YardInit`, without a log record **[code]**.

**Requests and chunk boundaries.** In the paths I traced, requests for log chunks, user chunks and metadata on a formatted disk stay inside one chunk. Two kinds do not **[code]**:

- **SysLog, when the system area has more than one chunk.** Reads start at 96 KiB and advance in steps of 128, 256 or 512 KiB, so one of them spans chunks 0 and 1. Buffered SysLog writes can do the same.
- **Metadata on an unformatted disk.** It is one request of any length up to the free size of the disk.

The file mapping must therefore check file boundaries, not chunk boundaries (section 5.4).

### 3.4 Space accounting

- `TChunkTracker` splits the disk into system areas, a log share and a user pool. Colours from GREEN to BLACK come from the free chunks in the user pool and in each owner's personal quota **[code]**.
- On disks below 800 GiB the log shares the user pool by default. The user pool is then already resized at runtime: `RecomputeCommonStaticLog()` moves chunks between the pool and the static-group log **[code]**.
- If the log has its own pool (`SeparateCommonLog`), that function does nothing. The static-group part is fixed at start and is 0 unless a static VDisk already exists **[code]**. A restart is also stricter than normal operation. With the default limits, a running PDisk could use 241 log chunks, but `Reset()` accepted at most 189 and otherwise ends in `ChunkQuotaError`. From 180 on, it needs a second attempt, which counts the chunks of all VDisks twice **[exp]**. This concerns block devices as well; see work item P0.7.
- **A start can need one more log chunk.** If the recovered position is at the usable end of the last chunk, `InitCommonLogger()` switches to a new one. If it is in the last usable sector, the nonce-jump record that every start writes, except in read-only mode, needs the next chunk. The two never happen in the same start, because after a switch the log stands at the beginning of an empty chunk. At BLACK the chunk is refused, and the PDisk does not start **[code]**.
- **The flush at the end of a log batch can need a chunk as well.** If `LogFlush()` does not get it, the process aborts **[code]**. A model of these functions reached both failures (Appendix B.13); see work item P0.9.
- `EAllocationPurpose` separates User, System, Maintenance (compaction) and Recovery allocations **[code]**.
- Nothing connects any of this to free space in a filesystem.

### 3.5 How a VDisk reacts

| PDisk answer | VDisk reaction |
|---|---|
| Colour YELLOW | Tablets are told to stop writing to the channel |
| Colour PRE_ORANGE | The VDisk refuses ordinary user writes. System writes pass through ORANGE, garbage collection through RED |
| `OUT_OF_SPACE` on a chunk reservation for compaction, huge blobs, fresh data, or the sync log | Handled: the operation is retried later or the write is refused |
| `OUT_OF_SPACE` on a chunk reservation for **replication, full synchronization or the chunk keeper** | Not handled. `CheckPDiskResponse` raises a PDisk error. The VDisk enters `StateDatabaseError`, reports `ERROR` and stays there until it restarts |
| `OUT_OF_SPACE` on a **log write** | The same terminal state |
| `ERROR` or `CORRUPTED` | The same terminal state |

All rows are **[code]**; Appendix A.2 lists every caller. Two consequences:

- The log needs a dedicated pool. The log colour is also merged into the VDisk's own colour, so a log pool that is too small would stop user writes on its own.
- The fourth row rarely matters today. Free space changes only through the PDisk's own allocations, and replication pauses at YELLOW. On a shared filesystem, space can disappear between two requests. These callers must therefore learn to survive a refusal before FileSet can be used (P0.8).

### 3.6 NodeWarden, BSC and monitoring

- A PDisk is identified by node and path **[code]**.
- Before the cluster configuration is known, distconf starts a temporary PDisk from **the path alone**, without `TPDiskConfig` **[code]**. The backend must be recognizable from the path.
- The feature flags and the first list of drives come from the start-up configuration of the node. Later, distconf can add drives from configurations that it finds in the metadata of other disks, and flags can change at runtime **[code]**.
- A changed `PDiskConfig` on a static PDisk is rejected by BSC. NodeWarden applies only slot count, slot units and slot size to a running PDisk **[code]**.
- `RetrieveDeviceType()` looks for "nvme" or "ssd" in the path before it uses the configured type **[code]**. A directory such as `/mnt/ssd-replacement/pdisk1` on a hard disk would be treated as an SSD, whatever the configuration says.
- The PDisk reports `TotalSize = Format.DiskSize` and `AvailableSize = free chunks × ChunkSize` **[code]**.
- The health check turns yellow, orange and red when `AvailableSize / TotalSize` drops below 12, 9 and 6 % **[code]**.
- BSC writes a PDisk's metrics to its database whenever `TotalSize` changes at all. Only `AvailableSize` and usage have a tolerance **[code]**.
- CMS Sentinel treats every state except `Normal` and the initial reading states as bad, including the reserved values 15 to 17 **[code]**.

### 3.7 Limits above storage

- **Database quotas** (`data_size_hard_quota`, `data_size_soft_quota`, per-pool-kind quotas) compare the logical size of tables, and optionally topics, with the limit. I saw no redundancy factor in this comparison **[code]**.
- **`DatabaseSpaceBlockColor`** in BSC blocks writes to a database when every group of one of its pools reaches the given colour. It is **off by default**. It works by the scope that a pool is bound to: static groups are not covered, pools of the root database usually are not, and serverless databases share the state of their shared database **[code]**.
- **Group capacity** in BSC is the size of the smallest VDisk × number of VDisks × data parts / total parts **[code]**.

### 3.8 Measured footprint

One node, erasure `none` **[exp]**. The disk had 34 MiB chunks, the default for small disks. The rest of this document calculates with 32 MiB, because FileSet sets `PhysicalChunkSize` (section 11.2).

| State | Log chunks | Data chunks |
|---|---|---|
| Empty database | 1 | 0 |
| 1.28 GB table, right after a 40 s write load | 4 | 101 |
| 3 minutes after `DROP TABLE` | 4 | 101 |
| 4 minutes after `DROP TABLE` | 4 | 11 |
| 52.5 MB table, 8 minutes after loading | 4 | 25 (static group 7, database 18) |

Two conclusions shape the design:

- **Small databases are dominated by chunk granularity.** 52.5 MB of data occupied 612 MiB in the database's VDisk. A sizing formula needs a fixed floor per VDisk, not only a multiplier.
- **Freeing space is slow at the VDisk level.** Deleting a file takes milliseconds; waiting for compaction took minutes. Limits must act early.

This is a single run on a release build. Work item P0.3 repeats it on the current code.

## 4. Proposed architecture

```
 VDisk ── TEvYardInit · TEvLog · TEvChunkReserve/Write/Read/Forget · TEvCheckSpace ──► PDisk actor
                                                                                  │
 TPDisk (PDisk thread, StateMutex)                                                ▼
 ┌────────────────────────────────────────────────────────────────────────────────────────────┐
 │ TKeeper:          log free list  |  data chunks: READY list, ABSENT list                   │
 │ TChunkTracker:    fixed log pool  |  user pool resized to the physical space               │
 │ PendingReserves:  reservations waiting for a chunk file                                    │
 └────────┬───────────────────────────────┬──────────────────▲────────────────────────────────┘
          │ reads and writes              │ layout,          │ tasks and results
          │ by linear offset              │ attach, detach   ▼
          ▼                               │            TFileSetOps (one thread per PDisk)
 TRealBlockDevice                         │            create, reserve, fsync, open, delete, scan, statvfs
 (threads and queues as today)            │                  │
          │                               │                  ▼
          ▼                               │            TFilesystemSpaceBroker (one per process)
 TAsyncIoContextFileSet ◄── IFileSetControl            free space, reserve, share of each PDisk
 linear offset → (file, offset in file)
          │
          ▼
 <path>/system   <path>/metadata   <path>/log   <path>/data/<chunk>
```

| Component | Change |
|---|---|
| `ydb/library/pdisk_io` | New `TAsyncIoContextFileSet` and `IFileSetControl`; new `IFilesystemOps` interface with a Linux implementation and a test double; directory support in `TIoContextFactoryOSS`; complete errno handling |
| `IBlockDevice`, `TRealBlockDevice` | Give access to `IFileSetControl`. Any failed `Setup()` becomes an open error with a reason. Threads, queues and I/O path stay as they are |
| `blobstorage_pdisk_data.h` | New format flag and a separate layout record |
| `blobstorage_pdisk_tools.*`, `WriteDiskFormat`, `ReencryptDiskFormat` | Format, re-encryption, obliterate and info for a directory; errors during formatting are returned |
| `TKeeper`, `TChunkTracker` | Separate free lists and counters for log and data; runtime pool limit; explicit records for log and metadata; restart reserve of the log |
| `TPDisk`, `TPDiskMon` | Waiting reservations, requests that wait for a file to be opened, file deletion, startup reconciliation, shred, counters |
| New `TFileSetOps`, `TFilesystemSpaceBroker` | See sections 6 and 8 |
| NodeWarden, `TPDiskConfig` | New settings; owns the broker |
| VDisk | One fix: a refused reservation must not end in the error state (section 3.5) |
| BSC, DSProxy | No code change required in v1 |
| `ydbd` CLI, `ydb-dstool`, `pdisktool`, docs | Directory support, quota calculator |

### 4.1 Alternatives considered

| Alternative | Why it was not chosen |
|---|---|
| One sparse file, as today | Crashes when the filesystem is full, and never returns space **[exp]** |
| One sparse file with `fallocate` per allocated chunk and hole punching on release | The cheapest option: one descriptor, no directory operations, DDisk direct I/O would keep working. But service data is not physically separate, one damaged inode loses the whole disk, copy tools handle such files badly, and the request asks for a set of files. Sections 6 to 10 apply to it almost unchanged, so it stays a fallback if per-chunk files show an unexpected problem |
| Several chunks per file (slabs) | Fewer files, but space returns only when a whole slab is empty |
| Loop device over a file | Needs root, and a full filesystem reaches the PDisk as an I/O error |
| A third quota layer for the filesystem in `TChunkTracker` | About ten colour and headroom functions would have to learn it. Resizing the existing pool gives the same result (section 8.2) |
| A path scheme such as `FileSet:/path` | Every tool would have to parse it. A directory is unambiguous, because directories are rejected today |

## 5. File layout and format

### 5.1 Directory

```
/var/lib/ydb/pdisk1/          mode 0700, owned by the user that runs ydbd (`ydb` in the shipped units)
├── unformatted               distconf metadata                      only before and during formatting
├── system                    format record and SysLog               fixed
├── metadata                  distconf metadata                      fixed
├── log                       log pool                               fixed
└── data/
    ├── 00000012              one file per existing chunk; the name is the chunk index in hex
    └── 0000002a
```

- All fixed files are fully allocated and overwritten with zeros at format time.
- `system` starts with the format record, so its offsets equal the linear offsets.
- **`unformatted`** is the whole disk of a prepared PDisk that has not been formatted yet: 96 KiB for the format area and 32 MiB for metadata, laid out like an unformatted device today. Formatting never changes this file and deletes it as its last step. A directory that has it holds no user data (section 11.4).
- The lock is an exclusive `flock` on the directory itself. It does not depend on files that formatting creates or deletes, and it also works through another name of the directory **[exp]**.
- The log is one file, not one file per log chunk. The pool never shrinks, so separate files would add nothing.
- A flat `data` directory is enough: 1 TiB of 32 MiB chunks is 32,768 files.
- `lost+found` is ignored, so the directory may be the root of its own ext4 filesystem.

### 5.2 Chunk index space

| Range | Owner | File |
|---|---|---|
| `[0, S)` | System chunks | `system`, only as long as needed |
| `[S, S+L)` | Log pool | `log` |
| `[S+L, S+L+M)` | Metadata | `metadata` |
| `[S+L+M, N)` | User data | `data/<index>` |

- `N` comes from the logical capacity. An index without a file costs only its SysLog entry and some memory.
- `S` is 1 in most installations (section 3.1).
- The initial log head is chunk `S`, exactly as today.
- Metadata uses one 32 MiB chunk with two slots instead of today's 64 MiB. This limits a metadata record to just under 16 MiB. The size becomes configurable.

### 5.3 Format record

- A new flag, `FormatFlagFileSet = 1 << 9`, marks the format.
- **`TDiskFormat` itself must not grow.** Its size is stored in every new format record, so a larger struct would also change newly formatted block-device PDisks, and older binaries could not read those after a downgrade.
- The range bounds go into a separate record at byte offset 4096 of each 32 KiB format sector. `TDiskFormat` ends at byte 1168 today **[code]**. The record is encrypted in the same stream and with the same key.

```cpp
#pragma pack(push, 1)
struct TFileSetLayout {          // 112 bytes, little-endian like TDiskFormat
    ui64 Magic;                  // fixed constant
    ui32 Version;                // 1
    ui32 Size;                   // sizeof(TFileSetLayout)
    ui32 SystemChunks;           // S, equals TDiskFormat::SystemChunkCount
    ui32 LogChunks;              // L
    ui32 MetadataChunks;         // M
    ui32 Reserved0;              // 0
    ui64 SystemFileSize;         // bytes, multiple of 4096
    ui64 Reserved1[8];           // 0
    ui64 Hash;                   // TPDiskHashCalculator over all preceding bytes, as in TDiskFormat
};
#pragma pack(pop)
```

- A FileSet flag without a valid layout record, or with an unknown version, is a format error. The PDisk does not start and never reformats because of it. The only exception is a format that was not finished, which the file `unformatted` shows (section 11.4).
- The size of the static-group part of the log is not stored. It follows from `L` (section 7.1).

Code that must carry the record **[code]**:

| Function | Change |
|---|---|
| `WriteApplyFormatRecord` | Write both records |
| `ReadChunk0Format` | Decrypt beyond `sizeof(TDiskFormat)`, where it stops today, and check the record. Replica repair copies the whole sector and needs no change |
| `ReencryptDiskFormat` | It passes only `TDiskFormat` to its worker today. Without a change, a key rotation would erase the layout record |
| `ReadPDiskFormatInfo` | It already decrypts the whole sector. It must parse the record and report it |

### 5.4 Address translation

`TAsyncIoContextFileSet` implements `IAsyncIoContext`. Each libaio request already carries its own descriptor, so translation is a lookup from the linear offset to `(file, offset in file)`.

- **A request must stay inside one file:** inside `system`, `metadata` or `log` as a whole, or inside one data chunk. Crossing a chunk boundary inside one of the three fixed files is normal (section 3.3).
- A request that leaves its file, or that addresses an index with no file assigned (section 6.1), is an internal error and is asserted.
- For I/O, files are opened with the same flags as today, `O_DIRECT | O_SYNC`, plus `O_NOFOLLOW` and `O_CLOEXEC`. Section 5.8 explains why `O_SYNC` stays. New chunk files are created through a separate descriptor without `O_SYNC` (section 6.3).
- A request of zero bytes, as `FlushAsync` submits it, is mapped to the file at offset 0. It passes through the device queue as today and stays an ordering barrier.
- Chunk files never grow through I/O, so submitting a request does not wait for block allocation.
- `DuplicateFd()` returns an invalid handle, because there is no single descriptor. DDisk then falls back to its slower path through PDisk events **[code]**.

The context has three modes:

| Mode | Linear range | When |
|---|---|---|
| **Opening** | First 96 KiB → `system` | After opening, to look for a complete format record. If `system` is missing or too short, the context starts in the next mode |
| **Unformatted** | The whole range → `unformatted` | After `UseUnformatted()`, if there is no complete format record. It is enough to read the format area and to read and write distconf metadata before formatting, which is addressed near the end of the device **[code]** |
| **Formatted** | The ranges of section 5.2 | After `SetLayout()` |

### 5.5 Control path

Today `TRealBlockDevice` creates its I/O context itself, before the format record is read, and nobody else can reach it **[code]**. FileSet needs a narrow interface for everything that is not I/O:

```cpp
// In ydb/library/pdisk_io, which does not know the on-disk structs of the PDisk.
// TPDisk fills the geometry from TDiskFormat and TFileSetLayout.
struct TFileSetGeometry {
    ui32 ChunkSize, SystemChunks, LogChunks, MetadataChunks, TotalChunks;
    ui64 SystemFileSize;
};

class IFileSetControl {
public:
    // Before and during formatting. The int results are 0 or an errno; these calls block
    virtual bool UseUnformatted() = 0;                           // false: there is no `unformatted`
    virtual ui64 GetUnformattedSize() const = 0;                 // size of `unformatted`
    virtual int CreateFixedFiles(const TFileSetGeometry&) = 0;
    virtual int RemoveUnformatted() = 0;                         // after the final format record
    // To the formatted mode, once per opened context
    virtual void SetLayout(const TFileSetGeometry&) = 0;
    // Data chunks
    virtual void AttachChunk(ui32 chunkIdx, TFileHandle fd) = 0; // the file is durable; fd is open for I/O
    virtual void DetachChunk(ui32 chunkIdx, std::function<void()> onClosed) = 0;
    virtual bool PinChunk(ui32 chunkIdx) = 0;                    // never blocks; false: open the file first
    virtual void UnpinChunk(ui32 chunkIdx) = 0;
    virtual int OpenChunk(ui32 chunkIdx) = 0;                    // may block, only on TFileSetOps; 0 or errno
    virtual TString GetErrorReason() const = 0;
};
```

`IAsyncIoContext` and `IBlockDevice` each get one new virtual method, `GetFileSetControl()`. It returns `nullptr` for every other backend, so their code paths do not change.

| Topic | Rule |
|---|---|
| **Layout** | `TPDisk` calls `SetLayout()` after it has read a complete format record, or inside `WriteDiskFormat()`. Formatting, re-encryption and normal work use separate `TPDisk` objects today **[code]**, so each has its own context, and `SetLayout()` is called at most once per context |
| **Metadata size before formatting** | `HandleNextWriteMetadata()` calls `DetectFileParameters()` on the path directly **[code]**, which fails for a directory. For FileSet it asks `GetUnformattedSize()` |
| **References** | `PreparePRead` and `PreparePWrite` compute the address and take a reference on the chunk. They make no filesystem call, because they run on the caller's thread, partly under `StateMutex`, and cannot return an error. `DestroyAsyncIoOperation()` releases the reference. It is called right after every completed request **[code]** |
| **Opening a file** | Never in `Submit()`. `TPDisk` pins a chunk when it accepts a request for it, in `PreprocessRequest()`, where it already counts the operations of each chunk **[code]**. It releases the pin where that count goes down again. If the file is not open, the request waits outside the device queue until `TFileSetOps` has opened it (section 5.6) |
| **Closing before deletion** | `DetachChunk()` accepts no new pins and references. When the last one is gone, it closes the descriptor and calls `onClosed`. Only then does `TFileSetOps` delete the file |
| **Errors from `Submit()`** | It makes no filesystem call. A data chunk without an open descriptor is an internal error. After any error the device enters its error state, as for any failed submit today **[code]**, with the file name in the reason |
| **Errors from `Setup()`** | Every failed check (lock, filesystem type, mount options, permissions, missing files) is returned as `FileOpenError` or `FileLockError`. `Initialize()` aborts the process on most other codes today **[code]**; P0.1 changes that too. `GetErrorReason()` supplies the text, because `TPDisk::Initialize()` knows only errno today **[code]** |

When the device has failed or is stopping, requests are destroyed only together with the device **[code]**. A detach may then never finish. `TFileSetOps` must therefore stop cleanly with deletions pending. The files stay, and the next start handles them (section 6.6). Requests that still wait for a file are answered like other queued requests of a stopping PDisk.

### 5.6 Open files

- The fixed files stay open. So do the data files, up to 4,096 per PDisk by default. That covers 128 GiB of 32 MiB chunks, more than the target deployment has on one filesystem. All FileSets of a process together use at most a quarter of its descriptor limit, which is 65,536 in the shipped systemd units **[code]**.
- **A READY chunk is already open.** `TFileSetOps` opens the descriptor for I/O after the new file is durable and before the chunk becomes READY. At startup, the check of the chunk files (section 6.6) leaves them open. As long as there are fewer files than the limit, no request ever waits for an `open`.
- Above the limit, the files that have been idle for the longest time are closed. A file with a pin or a reference is never closed.
- A descriptor must be closed before deletion counts as done: an unlinked file keeps its space while it is open **[exp]**.

**A request for a file that is closed:**

1. `PinChunk()` reports it without a filesystem call. The PDisk thread puts the request into a waiting list of this chunk.
2. `TFileSetOps` opens the file.
3. The PDisk thread queues the waiting requests of this chunk in their order of arrival.

Log writes and requests for other chunks go on meanwhile. The request must wait *before* the device queue, not inside it: a flush completes only after all operations that entered the queue before it **[code]**, so one closed file inside the queue would hold back every later log write. The barrier keeps its meaning, because it never covered requests that were not queued yet.

**`EMFILE` and `ENFILE`:** `TFileSetOps` closes idle files and tries again every 100 ms, between its other tasks, for up to 5 s. Only the requests for this file wait. After that, and at once after any other error such as `ENOENT` or `EIO`, the PDisk enters its error state with the file name in the reason.

### 5.7 Fixed footprint per PDisk

| File | Default | Depends on |
|---|---|---|
| `system` | 4.2 MiB | Logical capacity (256 GiB here) |
| `metadata` | 32 MiB | Setting |
| `log` | 544 MiB | Number of VDisk slots, section 7 |
| **Total** | **580 MiB** | |

### 5.8 Synchronous writes

**What makes a write durable.** Only the sync flag of the descriptor. `O_DIRECT` bypasses the page cache but makes nothing durable, and neither does `FlushAsync` (section 3.2).

| | `O_SYNC` | `O_DSYNC` |
|---|---|---|
| Durable when a write completes **[kernel]** | The data and all metadata of the file | The data and the metadata needed to read it back |
| Used in v1 | For every write: user chunks, `log`, `metadata`, `system`, formatting, shred | Nowhere |
| Candidate after L7 and L14 | | User chunks, `log` and, once the disk is formatted, `metadata`. These files are already allocated and do not change their size |

**Why `O_SYNC` stays the default.** The only comparison so far counted device writes and flushes on loop devices and found no difference (Appendix B.3). It says nothing about latency. Those loop devices also have no FUA (forced unit access, a single write that bypasses the volatile cache of the device) **[exp]**. With FUA, Linux can complete an `O_DSYNC` overwrite as one FUA write; with `O_SYNC` it writes and then flushes the cache **[kernel]**. What this means on the target devices is **[unmeasured]** (Q12).

**What keeps `O_SYNC` in any case:** the format record, the metadata and the SysLog that formatting writes, and the two passes of shred. Appendix B.12 shows how a weaker sync can leave one pass unwritten. New chunk files, the zero fill of the fixed files and the directories are made durable by explicit `fsync` calls (sections 6.3 and 11.4).

**Log batches.** `ProcessLogWriteQueue()` already collects waiting log records and ends each batch with one flush action **[code]**. v1 keeps this path and only puts the file mapping underneath.

Two larger changes are **later** work; nothing in the current code makes them necessary for v1:

- **Group commit:** writing without a sync flag and calling `fdatasync` once per batch. A batch that fits into one buffer, 128 KiB on NVMe and 256 KiB on SSD, is a single write already **[code]** and costs one flush on blocks that were written before **[exp]**. Only larger batches could save flushes. The change also needs a record of all dirty files, an order for data and log acknowledgements, and a defined reaction to a failed `fdatasync`.
- **An io_uring backend.** `TAsyncIoContextLiburing` exists, but nothing creates it **[code]**. Registered files would be a separate change in `ydb/library/pdisk_io`.

## 6. Chunk file lifecycle

### 6.1 States

The file state is separate from the existing `CommitState`:

```
            reserve space, fsync                    allocate
 ABSENT ───────────────────────────► READY ───────────────────► IN USE
    ▲        (no space: back to ABSENT) ▲                          │
    │                                   │ pool below its maximum   │ freed: record durable,
    │         delete, fsync             └──────────────────────────┤ no I/O in flight
    └──────────────────────────────────────────────────────────────┘ pool full enough
```

- **ABSENT**: the index is free and has no file.
- **READY**: the file exists, is fully allocated and durable, and belongs to nobody.
- **IN USE**: the chunk is reserved, committed or in quarantine.

An index is in no free list while its file is being created or deleted. Builds with shred support add a WIPING step before deletion (section 6.7).

### 6.2 READY pool and emergency reserve

`TFileSetOps` keeps the number of READY chunks between a minimum and a maximum. In between, freed chunks are reused without any file operation.

- **Minimum:** 12 + 2 per VDisk. **Maximum:** 2 more per VDisk. With two VDisks this is 16 to 20 chunks.
- If reservations are waiting, enough files for them are created on top.

The **emergency reserve** is the last 12 chunks, 384 MiB. Its size does not depend on the size of the pool. A request is granted only if enough chunks are left afterwards:

| Request | Chunks that must be left | Boundary it must stay above |
|---|---|---|
| Ordinary user writes | 13 | PRE_ORANGE: 12 free chunks |
| User writes a VDisk must accept to get out of a full state, and Recovery (replication, synchronization) | 8 | RED: 4 free chunks, plus the system reserve of 3 |
| System, compaction, sync log | 3 | BLACK: 2 free chunks |

- The numbers apply to READY files, and to the free chunks of a pool of up to about 8 GiB. In larger pools, some boundaries are percentages of the pool and therefore higher (Appendix C).
- They are one higher than the boundary, because a colour already applies *at* its boundary: the quota checks require `free − count > boundary` **[code]**. With 3 chunks left, nothing can be allocated any more **[exp]**.

Two existing mechanisms enforce these limits on the pool **[code]**:

- `MakeChunkLimits()` can apply minimum chunk counts per colour (`TightSpaceColorFloors`): BLACK 2, RED 4, ORANGE 8, PRE_ORANGE 12, YELLOW 16. They were made "so small disks keep a compaction runway". FileSet always turns them on, with the usual 13 % base instead of the 3 % of `EnableTightPDiskSpaceColors`.
- `SetAllocationReserves(system, maintenance)` keeps chunks above RED away from user writes and recovery. FileSet needs a system reserve of at least 3.

**The system reserve must be set at both call sites.** `TPDisk::AllocateChunkForOwner()` and `TPDisk::UpdateCompactionArbiter()` pass the control `SystemReserveChunks` on every call. Its default is 0, which turns the reserve off **[code]**. For FileSet, both must pass `Max(SystemReserveChunks, 3)`. The control can then raise the reserve, but not turn it off. With a reserve of 0, recovery took everything down to the last 3 chunks and left nothing for compaction **[exp]**.

**Why the numbers are fixed.** Without floors, the thresholds are mostly percentages of the pool. When other software fills the filesystem, the pool shrinks, and the thresholds shrink with it. With 366 chunks shrinking to 32 (10 in use, 22 READY), today's limits let user writes take 16 of the 22 files. Recovery and the remaining user writes took the rest, and nothing was left for compaction. With the floors, user writes stopped with 13 files left, and compaction still got its share after everybody else had taken theirs **[exp]**.

### 6.3 Creating chunk files

`TFileSetOps` creates the files that are missing in batches of at most 8, off the PDisk thread and without `StateMutex`:

1. Ask the broker for the space of the batch.
2. Create each file with `O_CREAT | O_EXCL` and `fallocate` the full chunk. Do this for all files of the batch before the first sync.
3. `fsync` each file.
4. `fsync` the `data` directory, once.
5. For each file, check that the size and the allocated blocks cover a full chunk, open the descriptor for I/O, and report the chunk READY.

- **A chunk becomes READY only if its own `fsync` and the `fsync` of the directory after it have both returned 0.**
- **One failed file does not stop the batch.** It is deleted, and the others go on. Deleting it matters: a failed `fallocate` on ext4 left 20 MiB allocated, while XFS left nothing **[exp]**. If the directory sync fails, no chunk of the batch becomes READY.
- **The order saves flushes.** With all files created before the first `fsync`, 8 files needed 9 flushes instead of 16 on both filesystems **[exp]**. The descriptor of steps 2 and 3 must not have `O_SYNC`. With it, every `fallocate` synced on its own, and the batch saved nothing (Appendix B.15).
- **The syncs of step 3 may overlap.** This saved more flushes: 8 files needed 3.4 on ext4 and 5.7 on XFS **[exp]**. The default is still one sync at a time, because the effect on creation time and on log writes is **[unmeasured]** (Q14).

**Sync errors must not get lost.** `IFilesystemOps` returns the `errno` of every call. Any result of a file or directory sync other than 0 is a failure, including `EROFS`, `EINVAL`, `EIO`, `ENOSPC` and `EDQUOT`; section 12.2 gives the reactions. FileSet code must not use `Flush()`, `FlushData()` or `FlushCache()` of `TFile` and `TFileHandle`: the first two report `EROFS` and `EINVAL` as success, the third `EROFS` **[code]**.

**No zero fill.** A 4 KiB write into space that was allocated but never written needs 2 flushes instead of 1, and on ext4 it writes 16 KiB instead of 4 KiB (Appendix B.3) **[exp]**. Filling the file with zeros before step 3 would avoid that, but every new chunk would be written twice. The effect on real devices is **[unmeasured]**, so v1 only allocates. The setting `chunk_prepare` lets L8 compare three strategies: `fallocate` only, zero fill before the chunk becomes READY, and zero fill of READY chunks while the PDisk is idle (Q13).

### 6.4 Reserving chunks

**Admission.** `ChunkReserve` runs on the PDisk thread under `StateMutex`:

1. Run the **admission check**, today's three checks of `AllocateChunkForOwner()`: free chunks, the colour after the allocation against `RefuseAtColor`, and headroom for the purpose. Colour and headroom include the personal quota of the owner and the static reserve of the others **[code]**. The checks count *available* chunks (section 7.4), which include space without a file yet. If one fails, answer `OUT_OF_SPACE`.
2. Charge the chunks to the owner at once, as for a normal allocation. Only the chunk numbers are still missing.
3. If enough READY files remain after the grant (section 6.2), and no request of the same or a better class is waiting, answer immediately.
4. Otherwise the request waits, and files are created with priority.

Because waiting requests are already charged, colours, `TEvCheckSpace` and headroom include them, and the same space is never promised twice.

**Order.** The class of a request is the existing `AllocationReserveRank(purpose)`: System and Maintenance first, then Recovery, then User. Its contract, that a purpose with better access is never refused where a worse one is granted **[code]**, then also holds for waiting requests. Within a class, requests are served in order of arrival. A request gets all its chunks or none. Nobody overtakes a request of the same or a better class, so small requests cannot starve a large one.

**Answers.** The queue is examined when files become READY, when chunks are released, when the pool changes, and in every PDisk cycle, at least every 10 ms.

| Event | Answer |
|---|---|
| Enough READY files | `OK` with the chunk numbers |
| The pool shrinks, and the request no longer passes the admission check behind the ones ahead of it (section 8.2) | `OUT_OF_SPACE` |
| It has waited 5 s (default) | `OUT_OF_SPACE` |
| The owner was re-initialized with a newer round, or removed | `INVALID_ROUND` or `INVALID_OWNER`, before `ReleaseUncommittedChunks()` runs |
| The PDisk stops or fails | As for other queued requests today: `CORRUPTED` if the request asks for it (`ReplyOnStop`), otherwise no answer **[code]** |

- Every outcome except `OK` returns the charge. Each request gets at most one answer. Its flags, headroom and estimated colour are those at the time of the answer.
- **Every `OUT_OF_SPACE` answer must be built with `NotEnoughDiskSpaceStatusFlags()`.** Without the flag `StatusNotEnoughDiskSpaceForOperation` the VDisk aborts the process **[code]**.
- To a VDisk, a timeout looks like a lack of space. The fresh-data gate then also refuses the client writes queued behind the request **[code]**. Waiting must stay rare; that is the purpose of the READY pool.

A simulation of these rules with random loads showed no double promise, no grant below its limit, and exactly one answer per request **[model]**.

**Implicit allocation** (`TEvChunkWrite` with `ChunkIdx == 0`) never waits. It takes a READY chunk if at least 3 remain afterwards, and otherwise returns `OUT_OF_SPACE`. The sync log already handles that by dropping its on-disk part **[code]**.

### 6.5 Releasing chunks

- Every path that returns a chunk to the free list (`DeleteChunk`, `ForceDeleteChunk`, `ChunkForget`, `ReleaseUncommittedChunks`, removing an owner) ends in the same place, `ReturnChunkToFreeList` or its equivalent. Log chunks return to the log list, data chunks to the READY list; the index range decides.
- A data chunk stays READY if the pool is below its maximum. Otherwise it is detached (section 5.5), its file is deleted, and the directory is synced.
- A reused chunk keeps old content, as on a device without trim. Old sectors fail the hash or nonce checks in the same way.
- Freed space is not counted until `statvfs` shows it. On XFS it appeared only after a delay **[exp]**.
- `TryTrimChunk` is disabled in this mode.

### 6.6 Startup reconciliation

Whether a directory is formatted at all is decided earlier (section 11.4). After that, the log is the only authority for **who owns a chunk**. The directory is the only authority for **which files exist**. After log replay, `TFileSetOps` checks the files, and the two are compared before any allocation:

| Chunk or file after replay | File | Action |
|---|---|---|
| `system`, `metadata`, `log` | Missing or wrong size | Do not start |
| Owned chunk | Complete | Normal |
| Owned chunk | Missing or shorter than a chunk | Do not start. Report the chunk and its owner. Never create an empty replacement. The operator restores the file, or obliterates the PDisk and lets replication rebuild it |
| Owned chunk or fixed file | Right size, but not all blocks allocated, or blocks shared with another file | Reserve again. If that fails, do not start and report how many bytes are missing |
| Free chunk | Complete | READY, or delete if the pool is full |
| Free chunk | Incomplete | Delete |
| Unknown file name | | Ignore, warn, never delete |

- **Lost reservations happen in practice.** `cp -a` of a partly written chunk file on XFS produced a file with 8 of 32 MiB allocated, and those blocks were shared with the original **[exp]**. A copied `log` file with holes would break decision D4.
- **Detection:** the `FS_IOC_FIEMAP` ioctl with `FIEMAP_FLAG_SYNC`. Ranges without an extent are holes; `FIEMAP_EXTENT_SHARED` marks shared blocks. It works for an ordinary user **[exp]**.
- **Repair:** `fallocate` fills holes. `FALLOC_FL_UNSHARE_RANGE` removes sharing on XFS and is called only if sharing was found. ext4 answers `EOPNOTSUPP` **[exp]**, but it has no reflink copies either **[kernel]**.
- **Shred builds:** a free chunk that still has a file counts as dirty, so its file is overwritten before it is deleted (section 6.7).
- **No start with a lost reservation.** Otherwise the next write to that chunk could turn a full filesystem into a device error. Freeing the reported number of bytes is enough to start again.
- **Read-only mode changes nothing on disk.** The same table applies, but every action is only reported. Nothing is created, extended, unshared or deleted, and the PDisk asks the broker for no growth.

### 6.7 Shred

In builds with `ENABLE_PDISK_SHRED`, freed chunks are marked dirty. They are not overwritten when they are freed, but later, when `TEvShredPDisk` asks for it: free dirty chunks get two passes, and VDisks are asked to move data out of dirty chunks they still use **[code]**. FileSet keeps this protocol:

- **READY and free log chunks** are overwritten in place by the existing code. `GetUnshreddedFreeChunk()` must scan both lists, and a log chunk returns to the log list.
- **Files that are going to be deleted** are the one difference. After `unlink`, the PDisk can no longer reach the old blocks, so it could never shred them. A dirty file therefore goes through the state WIPING first:
    1. `TFileSetOps` overwrites the whole file with the two passes of today's shred, 0x55 and then 0xaa. It uses `O_DIRECT | O_SYNC`, as today's shred writes do **[code]**, so a completed write is on disk. This does not depend on the setting `sync_mode` (section 11.2).
    2. When both passes are complete, the chunk is marked clean.
    3. Only then is the file deleted.
- **Buffered writes are not allowed in WIPING.** In a test on ext4 and XFS, nothing of two buffered passes reached the disk when the file was deleted right after them. With one `fsync` before `unlink`, only one of the two passes did **[exp]**.
- **After a restart, every free chunk that has a file counts as dirty,** whatever its mark says. A crash may have interrupted WIPING. It may also have left data in a chunk that was reserved and written but never committed, and such a chunk may have no dirty mark after a restart **[code]**. Its file either stays READY and is shredded in place later, or it goes through WIPING from the beginning before it is deleted. This runs in the background and does not delay the start.
- **ABSENT chunks are always clean.** This matters: shredding cannot finish while any chunk is dirty **[code]**. Log replay can bring back a dirty mark for a free chunk without a file. Reconciliation removes it.
- **Cost:** two extra chunk writes per deleted file, only in these builds, and only when the READY pool is full. After a restart, the next shred also overwrites the READY pool once more.
- The batch size for VDisks, today half of all free chunks **[code]**, uses available chunks (section 7.4).
- As today, data freed by a build without shred support is not covered.

### 6.8 Chunk locks

`TEvChunkLock` and `TEvChunkUnlock` are used by the PDisk page and by tests **[code]**. A lock for an owner takes READY chunks only and never waits. A lock for the log takes free log chunks. Both keep today's all-or-nothing rule.

## 7. Log pool and quota accounting

### 7.1 Log pool

- The pool is one fixed range with its own free list. Log chunks are never taken from user data and never returned to the filesystem.
- `SeparateCommonLog` is always on for this format. `InitializeKeeperLogParams` takes the size from the layout record.
- A part of `b = max(3, ⌊L / 8⌋)` chunks is **always** set aside as the existing bonus for static-group VDisks, even if no static VDisk is present. The rest, `L − b`, is the common part. Today the bonus is fixed at start, so a static VDisk that arrives later would get none until the next restart **[code]**. Lending the chunks and taking them back at runtime would save a few chunks and add a new failure case.
- Three chunks are the smallest useful static part. With two, taking the first one already makes the static part RED, so an ordinary log write of a static VDisk would never get a chunk from it (Appendix B.13) **[exp]**.

**Sizing.** Three existing rules interact **[code]**:

- VDisks are asked to cut the log when more than `max(4, ⌈VDisks × 5/4⌉)` chunks are used.
- The log colour thresholds are percentages: CYAN at 45 % free, YELLOW at 35 %, RED at 15 %, each at least one chunk apart.
- An ordinary log write that would bring the pool to RED is refused.

An 8-chunk pool would turn YELLOW at 3 used chunks, below the point where cutting even starts. The pool must be large enough to stay GREEN at the cut threshold plus one:

| VDisks per PDisk | Log pool, chunks | Common + static part | At 32 MiB |
|---|---|---|---|
| 1 to 3 | 17 | 14 + 3 | 544 MiB |
| 4 | 18 | 15 + 3 | 576 MiB |
| 8 | 24 | 21 + 3 | 768 MiB |
| 16 | 44 | 39 + 5 | 1.4 GiB |

This is a lower bound from arithmetic. It does not cover bursts: until a fresh segment is compacted, its data must stay in the log, and a VDisk's fresh buffer is 64 MiB by default. P0.3 has to confirm the numbers under load.

**Later:** separate colour thresholds for small dedicated pools could roughly halve the size.

**Highest occupancy and restart.** GREEN at the cut threshold is not enough. The PDisk must also start again when the log is as full as it can get. Four rules guarantee this:

1. **Log writes never take the last chunks.** The colour rules refuse every allocation that would make the common part or the static part BLACK **[code]**. The chunks that can never be taken in this way are the **restart reserve**. The table shows how many chunks log writes can use at most, flushes included **[model]**:

    | Log pool | Ordinary writes of dynamic VDisks | Ordinary writes of static VDisks | All log writes | Restart reserve |
    |---|---|---|---|---|
    | 17 | 12 | 14 | **14** | 3 |
    | 18 | 13 | 15 | **15** | 3 |
    | 24 | 18 | 20 | **20** | 4 |
    | 44 | 34 | 39 | **39** | 5 |

    The last writes are those that may be written in RED: records that delete chunks or move the retention point. Every pool of 8 to 64 chunks has a reserve of at least 2 **[exp]**. `log_pool_chunks` cannot be set below 8.

2. **A start may take chunks from the reserve.** `InitCommonLogger()` and `LogNonceJump()` first ask in the normal way and take a reserve chunk only if that is refused. One start needs at most one chunk, and this covers both steps: if the start switches to a new chunk, the nonce-jump record fits into it; if it does not switch, only the record can need a chunk (section 3.4). I checked this for every possible position in a 32 MiB chunk (Appendix B.13).
3. **Reserve chunks are counted separately and do not change the colours.** Otherwise the first one would make the log BLACK. Every log record would then be refused, also those that let the log be cut, and the PDisk could never recover. When log chunks are freed, the reserve is refilled first, then the static part, then the common part.
4. **Log writes keep a margin at the end of the last chunk.** If the pool cannot give another chunk in the normal way, a record is refused with `OUT_OF_SPACE` when it would leave less than one eighth of the current chunk free, 4 MiB or 1,024 sectors. Only the flush of a batch and restarts may use the margin. The flush then always finds its chunk or its sector, so `LogFlush()` no longer aborts. A restart uses one sector.

Together: from the highest occupancy, about 1,000 restarts in a row fit into the current chunk. Only the next one takes a reserve chunk, and that gives room for at least 1,000 more. Even if the VDisks fill the log again after every restart and never cut it, a pool of 17 chunks survived 4,113 restarts in a row **[model]**. The shipped systemd units restart `ydbd` after one second, any number of times **[code]**, so a crash loop is a realistic case. After such a start the log is RED as before, and VDisks can write the records that let it be cut. If the reserve is used up as well, the PDisk does not start and names the log pool as the reason.

### 7.2 Quota records

`TChunkTracker` gets exactly the chunks that exist, `S + L + M + P`, where `P` is the user pool of section 8.2. It never sees the logical capacity.

| Record in `GlobalQuota` | Size | Charged at start |
|---|---|---|
| `OwnerSystemLog` | S | |
| `OwnerSystem` (common log) | L − b | Used log chunks, as many as normal operation can take from this part |
| `OwnerCommonStaticLog` | b | The next used log chunks, with the same kind of limit |
| Restart reserve of the log | A counter, no record: the chunks of both parts that normal operation cannot take | The rest of the used log chunks |
| `OwnerMetadata` (no record today) | M | |
| `OwnerSystemReserve` | 0. The size, today a constant of 5, becomes a parameter. This record is not the system reserve of section 6.2 | |
| `OwnerBeginUser` (user pool) | P | Chunks in use, per owner |

- **`Reset()` must accept any log use from 0 to L, in one attempt.** Today all used log chunks are charged to the common part alone, with a limit, and the second attempt counts user chunks twice (section 3.4). Accepting the count is only the first half of a start; the second half is the log chunk that `InitCommonLogger()` may need (section 7.1).
- **Used log chunks are charged in the order and up to the limits of normal operation.** The colours after a restart are then the same as before it, and log writes cannot get further than before.
- **Why `OwnerSystemReserve` is 0.** Metadata has its own record, and the emergency reserve is inside the pool. A record of 5 chunks would stop a restart on a full filesystem: `Reset()` failed as soon as fewer than 4 READY files were left **[exp]**.

### 7.3 Startup order

1. Read the format and layout records; `SetLayout()`.
2. Read the SysLog and replay the log.
3. Check the fixed files and scan `data/` on the `TFileSetOps` thread. This is a new initialization phase.
4. Reconcile (section 6.6).
5. Register with the broker with the current use. The first `statvfs` gives `P`.
6. `Keeper.Reset()` with the records above.
7. `InitCommonLogger()` and `LogNonceJump()`, if necessary with a chunk of the restart reserve.
8. Answer requests and reports. Fill the READY pool.

Nobody can see the logical capacity as free space, because nothing is answered before step 8.

### 7.4 Free-chunk counters

`TKeeper::GetFreeChunkCount()` returns one number today and is used in about a dozen places **[code]**. FileSet needs four counters:

- **Free log chunks.**
- **READY:** data files that belong to nobody.
- **Available:** what may still be promised, `P − in use − waiting`. It includes READY files, files being created, and growth, that is, space that does not have a file yet.
- **ABSENT:** free indexes without a file. It says nothing about space and is used only to choose the next index.

| User | Counter |
|---|---|
| `AllocateChunkForOwner` (admission) | Available |
| `TCompactionArbiterSpace::Fits`, headroom counters in `UpdateCompactionArbiter` | Available |
| `WhiteboardReport` | Available |
| Shred batch size in `ProgressShredState` | Available |
| `LockChunksForOwner` and the lock answers | READY for owners, free log chunks for the log |
| `GetUnshreddedFreeChunk` (uses the lists directly) | READY and free log lists |
| `TPDiskMon::UpdateStats` (uses the list counters) | Available. Otherwise the sensors for free and used space would count ABSENT chunks as free |
| Trimming | Not used in this mode |

For block devices, the first three counters return today's number, and ABSENT is 0.

## 8. Free space on a shared filesystem

### 8.1 Space broker

One `TFilesystemSpaceBroker` per `ydbd` process, created by NodeWarden. PDisks are grouped by `st_dev`. Every second, and after each batch of file operations, the broker calls `statvfs` on each PDisk directory and on the mount point. For PDisk *i*:

- `used_i`: chunks in use (section 6.1), without waiting reservations
- `ready_i`, `creating_i`: READY files, and files being created
- `absent_i`: ABSENT indexes
- `fixed_i`: size of the three fixed files in bytes
- `C_i`: chunk size in bytes. It may differ between the PDisks

The filesystem has two budgets, one in bytes and one in files. Divisions round down. `sub()` never goes below zero, so the formula can be translated to unsigned types as it stands:

```
sub(a, b) = a > b ? a − b : 0

bytes_i   = f_bavail × f_frsize, for the directory of PDisk i
files_i   = f_favail, for the directory of PDisk i
bytes_fs  = largest bytes_i, including the mount point
files_fs  = largest files_i, including the mount point
pending_i = files that PDisk i has been allowed to create
            and whose fallocate had not returned when the sample was taken

A_bytes   = sub( bytes_fs, reserve + sum of (pending_i × C_i) )
A_files   = sub( files_fs, 1024 + sum of pending_i )

cap_i     = min( absent_i,
                 sub( sub(physical_limit_i, fixed_i) / C_i, used_i + ready_i + creating_i ),
                 sub( min(bytes_i / C_i, files_i), pending_i ) )            in chunks

b_i       = share of A_bytes by weight, but at most cap_i × C_i
f_i       = share of A_files by weight, but at most cap_i
            in both, what a capped PDisk leaves is divided among the others in the same way

growth_i  = min( b_i / C_i, f_i )                                          in chunks
raw_i     = used_i + ready_i + creating_i + growth_i
```

- **Chunk sizes may differ.** Each PDisk converts its own share of the bytes with its own chunk size and rounds down. The sum of all promises therefore stays within both budgets, and a PDisk loses less than one chunk to rounding. The alternative, one chunk size per filesystem and an open error for a mismatch, was rejected: a PDisk with intact data would then not start after its directory was moved, or after a neighbour was formatted with another size.
- **`f_bavail`, not `f_bfree`.** ext4 reserves 5 % of the blocks for root by default. `ydbd` cannot use them, and only `f_bavail` leaves them out **[kernel]**.
- **Directory quotas.** On XFS, `statvfs` on a directory with a project quota shows the quota or the free space of the filesystem, whichever is smaller **[exp]**. Such a quota limits only its own PDisk, through `cap_i`. The other PDisks receive what it cannot use.
- **Inodes** are treated in the same way, including inode quotas **[exp]**. 1,024 inodes stay free for other software. If a filesystem reports no inode limit (`f_files = 0`), the inode terms are left out.
- **`physical_limit`** is in bytes and includes the fixed files. If it is not set, its term is left out. If it is below the current use, growth is 0, and nothing is deleted.
- **Files being created** count in the PDisk's own pool. The pool does not shrink for a moment while a batch is created, and the same bytes are not promised to somebody else. `TFileSetOps` reports each file to the broker as soon as its `fallocate` has returned, because from then on every new sample shows its space **[exp]**. Counting it as pending for longer would count it twice and move the pools for no reason **[model]**.
- **If `statvfs` fails.** If it fails on the mount point, for example for lack of permission or because a container sees only part of the filesystem, `bytes_fs` and `files_fs` are the largest values of the PDisk directories that can be read. This can only underestimate the free space, because no directory shows more than its filesystem has. If it fails on a PDisk directory, that directory is left out, and its PDisk gets no growth.
- **The filesystem reserve** is left for other software. Default: 5 % of the filesystem, at least 512 MiB. If PDisks disagree, the largest value wins.
- **If a file cannot be created although `statvfs` shows space**, growth is 0 for 10 s, and then one file is tried. The pause doubles after each failure, up to 5 minutes. A user quota has this effect: `fallocate` fails, but `statvfs` does not show the limit **[kernel]**.

The promises never exceed the free space. A share is not a fixed partition. It is recalculated as space is used, so one busy PDisk can take most of the free space. It stops when its current share reaches its own YELLOW threshold, so with *n* PDisks about *n* times that amount stays unused.

### 8.2 Effective pool

The user pool `P` follows `raw_i` with damping. A step is 2 % of the pool, at least 2 chunks.

- **Down: immediately.** `P` is rounded down to a whole step, but never below `used + ready + creating`.
- **Up: only if the gain is at least two steps**, again rounded down.

Without damping, `TotalSize` would change with almost every report and cause a BSC transaction each time (section 3.6). Rounding alone is not enough, because a neighbour could move the value back and forth across a boundary. With the rules above, a neighbour that took and returned one chunk every second for 10 minutes caused no change after the first second **[model]**.

**Resizing.** The PDisk thread changes the pool in `TPDisk::Update()`, under `StateMutex`, just before `UpdateCompactionArbiter()`:

1. **If the pool shrinks, release the charges** of all waiting reservations.
2. **Change the limits:**
    1. Set the record `OwnerBeginUser` in `GlobalQuota` to `P`. `SetTotal()` must not be called there, because it would redistribute the system records.
    2. Set the limit of `SharedQuota`. This recalculates the colour boundaries.
    3. `OwnerQuota->SetTotal(P)` for the personal quotas.
    4. `RecomputeStaticReserve()`.
    5. Recalculate `ColorBorderOccupancy`. Today this happens only at start and when the border changes **[code]**.
3. **If the pool has shrunk, admit the waiting reservations again,** in the order of section 6.4. Each one runs through the admission check with the new limits. If it passes, it is charged again and keeps its place and its deadline. If not, it is answered with `OUT_OF_SPACE`; it has no charge left.

- **The same function decides both times.** Step 3 checks free chunks, `RefuseAtColor`, personal quota, static reserve and headroom exactly as for a new request, and the requests ahead are charged first. After a shrink, no request goes on waiting that would be refused if it arrived now behind the same requests.
- **The table of section 6.2 is not enough for this check.** Example: a pool shrinks from 768 to 510 chunks with 491 in use, and one ordinary user write for one chunk is waiting. It would leave 18 chunks, more than the 13 of the table. But PRE_ORANGE starts at 25 free chunks in this pool, so the write is refused **[exp]**. Personal quota and static reserve can refuse a request in the same way (Appendix B.14).
- **A growing pool needs no check.** Every waiting request keeps its charge. Checking again could refuse a user write only because a compaction arrived after it and is now counted first **[exp]**.
- **The free count cannot become negative.** After step 1 only chunks in use are charged, and `P` is never below them.
- Completion threads read the quota records without the mutex. During the change they can see more free space than there is, as they could just before, but never less.

Step 2 is what `RecomputeCommonStaticLog()` does today, plus the last item **[code]**. The compaction arbiter runs next in the same cycle and sees the new values. Shrinking the tracker from 366 to 116 chunks and growing it again restored every value, and after 194,000 random changes with waiting requests the tracker was always in the same state as a new one with the same limit and charges **[exp]**. Colours, headroom, owner quotas, static-group reserve and reports then follow without further changes.

### 8.3 Reported sizes

| Value | Today | FileSet |
|---|---|---|
| `TotalSize` | Logical size | Fixed files + effective pool |
| `AvailableSize` | All free chunks | Available chunks (section 7.4) |
| `UserChunkPoolSize`, slot sizes | From the pool | Same formula, effective pool |
| PDisk sensors for total, free and used space | Logical size, all free chunks | Same basis as the two rows above |
| Logical size | | New field, for information |

Both sizes have to change together. A PDisk with 1 TiB of logical capacity and 3 GiB left on the filesystem looks almost empty with today's values. If only `AvailableSize` were corrected, it would stay red in the health check forever.

### 8.4 What happens when space runs out

| Situation | Behaviour |
|---|---|
| The filesystem fills with YDB data | Free chunks decrease and colours worsen in the usual order: tablets stop at YELLOW, user writes at PRE_ORANGE; compaction and garbage collection continue |
| Other software fills the filesystem while logical capacity remains | Growth becomes 0, and the pool shrinks to the chunks in use + READY files. Ordinary user writes stop while at least 13 READY files are left. Those files already exist, so system writes, deletes, compaction and logging continue. The reason shown is "filesystem", not "PDisk" |
| The emergency reserve is used up as well | With 3 chunks left, the colour is RED, and every further allocation is refused, because it would lead to BLACK. Manual action, as today. Reads and log writes still work |
| Space returns | `statvfs` shows it, the pool grows, READY is refilled, colours recover without a restart |
| The PDisk reaches its configured limit, a directory quota or its logical capacity | Same colours; the reason names the limit |
| Inodes run out | Same as a full filesystem; reason "inodes" |
| The log pool is under pressure | VDisks are asked to cut the log, as today; independent of the filesystem. At the highest occupancy, log writes are refused, the process does not abort, and a restart still works (section 7.1) |

### 8.5 Known limits

- **Several processes.** Two `ydbd` processes on one filesystem do not know about each other, so each overestimates its share. Data stays safe, because everything handed out is already allocated, but warnings come late. Such installations should set a limit per PDisk. Coordination between processes is **later** work.
- **Fast neighbours.** Between two samples, other software can take space that was already promised. Creating a file then fails, waiting reservations are refused, and the pool shrinks. Nothing that was handed out is affected.

## 9. VDisks, groups and redundancy

**A filesystem is one failure domain.** All PDisks on it can fail, become read-only or run out of space together. The loss of one filesystem must stay within what the erasure scheme tolerates:

| Scheme | Several PDisks of a group on one filesystem |
|---|---|
| `mirror-3-dc` on 3 nodes, 3 PDisks per node | Acceptable. The filesystem equals one data-centre realm, whose loss is tolerated |
| `block-4-2` | At most 2 of the 8 fail domains, and then the node must not hold any others |
| `none` | No tolerance in any case |

- PDisks on one filesystem should share the same `disk_scope` when fail domains are calculated at that level.
- v1 documents the rule and shows the filesystem ID of each PDisk. Enforcement in BSC placement is **later** work.

**Moving a VDisk inside one filesystem** does not improve reliability and temporarily needs space for both copies. If space runs low, replication pauses, which it already supports as long as its reservations are not refused **[code]**; P0.8 covers the refusal. BSC checks available space when it chooses a target **[code]**, which is another reason to report shares honestly.

**Groups fill together.** Group capacity follows its smallest VDisk, so one node with a fuller filesystem limits the whole group. Equal filesystem sizes per fail domain are recommended.

**Other settings.**

- FileSet PDisks always report `IsTinyDisk = true`. Today this follows the logical size. It reduces the number of huge-blob slot classes and the level-0 compaction width **[code]**, which suits small data.
- `EnableVDiskHeapAllocator` may reduce the per-VDisk floor. It should be measured, not assumed.

## 10. Quota model

### 10.1 Three layers

| Layer | Limits | Role |
|---|---|---|
| Effective pool and colours | Physical chunks per PDisk | Always on, protects the storage |
| `DatabaseSpaceBlockColor` | Writes to a database whose pool is physically full | **Must be enabled** in FileSet clusters. Recommended: block at YELLOW, unblock at LIGHT_YELLOW |
| `data_size_hard_quota` and `data_size_soft_quota` | Logical data size of a database | Set by the operator, gives users a clear and early error |

- Database quotas alone are not enough. They do not see redundancy, indexes in BlobStorage, garbage that waits for compaction, or other databases and software on the same filesystem.
- The block colour does not protect everything (section 3.7). System tablets in static groups are protected only by the colours. Serverless databases stop together with the shared database that stores their data.

### 10.2 Formula

```
usable_i   = pool_i − free chunks at the YELLOW threshold − floors of the VDisks on PDisk i
raw        = sum over groups of (smallest usable share of its VDisks × number of VDisks)
hard quota = raw / R / O
soft quota = 0.9 × hard quota
```

- **R** is total parts / data parts: 1 for `none`, 1.5 for `block-4-2`, 3 for `mirror-3-dc`.
- **R = 6 for `mirror-3-dc` if one data centre or node may stay away for long.** Writes then go to 4 copies in the two remaining realms. The capacity-planning docs ask for a factor of 6 if this may last long enough to overwrite a large part of the data, or if data centres are taken out one after another **[code]**. In a 3-node cluster, the outage of any node has this effect. With R = 3, a cluster close to its quota can run out of space during a long outage.
- **O** is storage overhead. The same docs give a median of 2 **[code]**; the experiment gave about 2.3 right after a write load, once the floor is excluded **[exp]**. Use 2.5 until P0.3 provides better data.
- **Floor**: 16 chunks per database VDisk and 8 per static VDisk, from one measurement **[exp]**.

### 10.3 Examples

32 MiB chunks, 17 log chunks, one static and one database VDisk per PDisk, O = 2.5. "Other" is space used by other software. Quotas are rounded down.

| Configuration | Filesystem per node | Other | Pool per PDisk | Usable per PDisk | Hard quota |
|---|---|---|---|---|---|
| `mirror-3-dc`, 3 nodes × 3 PDisks | 40 GiB | 2 GiB | 11.4 GiB | 9.8 GiB | 11.7 GiB; with R = 6: 5.8 GiB |
| `mirror-3-dc`, 3 nodes × 3 PDisks | 20 GiB | 1 GiB | 5.4 GiB | 4.2 GiB | 4.9 GiB; with R = 6: 2.4 GiB |
| `block-4-2`, 8 nodes × 1 PDisk | 20 GiB | 1 GiB | 17.4 GiB | 15.3 GiB | 32.6 GiB |
| `none`, 1 node × 1 PDisk | 10 GiB | 1 GiB | 7.9 GiB | 6.5 GiB | 2.6 GiB |

The examples assume XFS, or ext4 without blocks reserved for root. With the ext4 default of 5 %, that space is lost in addition to the filesystem reserve. On a filesystem used only for data, `mkfs.ext4 -m 0` or `tune2fs -m 0` avoids this; otherwise `filesystem_reserve` can be lowered.

### 10.4 Tooling

- **v1:** `ydb-dstool` prints the recommended quotas for a database from current pools and groups, for normal operation and for a long outage (R = 6). It warns if the sum of all quotas exceeds the physical capacity. It does not change them.
- **Later:** BSC or CMS keeps quotas in line with physical capacity automatically.

## 11. Configuration and lifecycle

### 11.1 Example

```yaml
feature_flags:
  enable_file_set_pdisk: true
host_configs:
- host_config_id: 1
  drive:
  - path: /var/lib/ydb/pdisk1        # an existing, prepared directory
    type: SSD
    disk_scope: fs-data              # only with fail_domain_type: disk_scope; same value for this filesystem
    expected_slot_count: 2
    pdisk_config:
      file_set:
        logical_size: 274877906944   # 256 GiB
```

### 11.2 Settings

New message `TFileSetConfig` in `TPDiskConfig`, field 2014 (2013 is the highest used today):

| Setting | Default | Takes effect |
|---|---|---|
| `logical_size` | Filesystem size at format time | Format only |
| `log_pool_chunks` | From `expected_slot_count`, section 7.1; at least 8 | Format only |
| `metadata_size` | 32 MiB, rounded up to whole chunks. One metadata record may use at most half of it | Format only |
| `physical_limit`, bytes, including the fixed files | None | PDisk restart |
| `filesystem_reserve` | 5 %, at least 512 MiB | PDisk restart |
| `space_weight` | 1 | PDisk restart |
| `ready_chunks_min`, `ready_chunks_max`, reservation wait time, limit of open files | Sections 5.6 and 6.2. The minimum cannot be set below 12 | Immediately, through `PDiskControls` in the immediate control board |
| `create_batch_max`, `create_parallel_syncs` | 8 files, 1 sync at a time (section 6.3) | Immediately, as above |
| `sync_mode` | `O_SYNC`. `O_DSYNC` applies only to user chunks, `log` and formatted `metadata` (section 5.8) | Tests only, until L7 and L14 have passed |
| `chunk_prepare` | `fallocate` only. Alternatives: zero fill before READY, zero fill when idle (section 6.3) | Tests only, until L8 has been evaluated |
| `allow_unsupported_filesystem` | false | Tests only |

- Existing `PhysicalChunkSize` defaults to 32 MiB for this format. PDisks on one filesystem may use different sizes, because the broker shares bytes (section 8.1). Smaller chunks need more study (open question Q2).
- `expected_slot_count` is mandatory. `expected_slot_size` and `max_slots` are rejected for a directory in v1: they derive the slot count from the drive size **[code]**, and a directory has no fixed size.
- `type` is taken from the configuration only, never guessed from the path.
- `PlainDataChunks` is not supported in v1. Such chunks have no sector hashes, so a damaged or swapped file could go unnoticed.
- A larger `logical_size` allows later growth but makes every SysLog record larger: 84 sectors at 1 TiB against 22 at 256 GiB, times 3 replicas.

### 11.3 Feature flag

`enable_file_set_pdisk` guards **formatting only**:

| Action | Flag needed |
|---|---|
| Format a prepared directory when a PDisk starts | Yes |
| Open an existing FileSet | No. A warning is logged if the flag is off |
| Read or write metadata before the configuration is known (`MetadataOnly`) | No. Such a PDisk never formats, creates no chunk files and does not register with the broker |
| `disk obliterate`, `disk format`, `disk info` on the command line | No |

- Turning the flag off therefore never makes data unavailable.
- With configuration V2, distconf reads metadata before the stored cluster configuration is known, and it can find further directories in that metadata (section 3.6). Neither needs a special rule, because reading is not guarded.
- A new drive and the flag can reach a node in any order. Enable the flag before adding FileSet drives. A PDisk that starts before the flag has arrived is not formatted and reports the reason; restarting it is enough.
- NodeWarden must read the flag from `AppData()->FeatureFlags`, which follows runtime changes. Its own `Cfg->FeatureFlags` is a copy from process start **[code]**.

### 11.4 Lifecycle

| Step | Behaviour |
|---|---|
| **Prepare** | `ydbd admin blobstorage disk obliterate <directory>`, as for devices today, run by the user that runs `ydbd`; details below |
| **Missing mount** | An empty directory has neither `system` nor `unformatted`. The PDisk reports an open error and never formats. This is why preparation is explicit |
| **First start** | Checks the filesystem and formats the directory; details below |
| **Start** | Section 7.3 |
| **Filesystem enlarged** | Picked up within seconds, up to the logical capacity |
| **Logical capacity too small** | Replace the PDisk: move VDisks away, obliterate, format with a larger value |
| **Read-only mode** | No file is created, deleted or reallocated |
| **Retire** | Move VDisks away, stop the PDisk, delete the directory |

**State of a directory.** Every start decides it before it changes anything:

| `unformatted` | Format record in `system` | State |
|---|---|---|
| Exists | Missing, unfinished or unreadable | **Unformatted.** The metadata is in `unformatted`. If the feature flag allows it, the PDisk formats the directory from the beginning |
| Exists | Complete | **Formatted.** Only the last step of formatting is missing: delete `unformatted`, sync the directory, start |
| Missing | Complete | **Formatted** |
| Missing | Missing, unfinished or unreadable | **Not prepared, or damaged.** Open error. The PDisk never formats |

- A PDisk answers its first request only after `unformatted` has been deleted durably. So a directory with this file never holds user data, and formatting it again is always safe.
- The format area inside `unformatted` is checked as on a device today: it must be zero or hold a valid metadata sector. Anything else, for example because of a wrong PDisk key, is an error.
- Read-only and `MetadataOnly` PDisks use the same table but delete nothing.

**`obliterate <directory>`** knows no configuration, so it creates only what an unformatted PDisk needs:

1. Check the filesystem as at startup (section 12.3). Refuse the directory if it contains anything that a FileSet does not have; `lost+found` is allowed. If neither `system` nor `unformatted` exists, accept the directory only without chunk files and `log`. It is then empty, or an earlier preparation was interrupted.
2. Lock the directory. Refuse if a running process holds the lock.
3. If `system` exists, overwrite its first 96 KiB with zeros and sync. From here on, the directory no longer counts as formatted.
4. Delete `log`, `metadata`, a leftover `unformatted.new` and all files in `data/`, and then `system`. Create `data/` if it is missing.
5. Create `unformatted.new` with zeros: 96 KiB for the format area plus 32 MiB for metadata, or the value of a new option `--metadata-size`. Sync it and rename it to `unformatted`.
6. Sync `data/` and the directory itself.

If it is interrupted, it has to be repeated: a formatted directory counts as not prepared until step 5 is complete. `disk format <directory>` runs the same steps first.

**First start** of a prepared directory. "As today" refers to `WriteDiskFormat` **[code]**:

1. Check filesystem type, mount options and space: fixed files plus 64 data chunks, about 2.6 GiB. This is a technical minimum, not a useful size (Appendix C). Space held by leftover files counts as free.
2. The metadata that distconf stored in `unformatted` has already been read into memory. If it cannot be read, the PDisk does not format. Both as today.
3. **Check that the metadata fits.** It may use at most half of the slots of the configured `metadata` file, so that a later update always finds free slots for the new copy. If it does not fit, the format fails here. Nothing has been changed, the PDisk names both sizes and still serves metadata requests, and the operator sets a larger `metadata_size`.
4. Delete what an earlier attempt left: chunk files, `log`, `metadata`, `system`.
5. Create `system`, `metadata` and `log` with their final sizes: `fallocate`, zeros, `fsync` of each file. Then sync `data/` and the PDisk directory. `O_SYNC` covers a file, but not its directory entry **[kernel]**.
6. `SetLayout()` switches to the formatted mode.
7. Write the format record with the "unfinished" mark, as today.
8. Write the metadata to `metadata`. Read it back and compare it with the copy in memory.
9. Fill the SysLog, as today.
10. Write the final format record. From here on, the new copy of the metadata counts.
11. Delete `unformatted` and sync the directory.

- **A crash at any point leaves a readable copy of the metadata.** Until step 10 is complete it is the one in `unformatted`, which no step before the last one touches. After that it is the one in `metadata`, which is durable since step 8.
- **Any error in steps 4 to 10 is a failed format.** Every write is checked, which `WriteDiskFormat()` does not do today (section 3.2). The final record is not written, the PDisk goes into its error state with the reason, and the next start begins again. If step 11 fails, the next start repeats only this step.
- The final record is written only when everything it describes is durable.
- Block devices keep today's order, in which the metadata exists only in memory for a while. P0.10 adds only the two checks: that it fits, and that every write succeeded.

**Copies of the metadata on other disks.** Formatting a FileSet does not rely on them. `obliterate`, a lost filesystem and a replaced disk do, as on block devices. This is the rule for the operator:

- Distconf accepts a configuration only with a quorum: a strict majority of the data centres, each with a strict majority of its drives, and the quorum of every static group **[code]**.
- All PDisks on one filesystem count as one copy, because they are lost together. **The minimum is that the quorum still exists without any PDisk of this filesystem.** With one filesystem per node and a static group that uses every PDisk **[code]**:

    | Cluster | Must be available besides this filesystem |
    |---|---|
    | `mirror-3-dc`, 3 nodes × 3 PDisks, each node is a data centre | Both other filesystems, with at most one PDisk missing in total |
    | `block-4-2`, 8 nodes × 1 PDisk | 6 of the other 7 |
    | 1 node | Cannot be met |

- If the minimum is not met, for example on a cluster with one node, the operator must not obliterate the directory before saving the metadata: `disk metadata read` before, `disk metadata write` into the prepared directory afterwards, and only then start `ydbd`. Both commands exist **[code]** and must work with a directory (F8).

## 12. Failures and durability

### 12.1 Guarantees

| Event | Guarantee | Mechanism |
|---|---|---|
| Process crash or power loss during file creation | At most unused files | Handed out only after both `fsync` calls have succeeded |
| The same during deletion | At most an unused file that reappears | Deleted only after the freeing record is durable |
| The same during formatting | The format starts again, and the metadata of distconf is still readable | The final record is written last, and `unformatted` is deleted only after it |
| Restart with the log at its highest occupancy | The PDisk starts, and VDisks can cut the log | Restart reserve and margin (section 7.1) |
| Torn write | Detected as today | Sector hashes, 3 replicas of SysLog and next-chunk references |
| Write to an owned chunk on a full filesystem | Succeeds | Blocks reserved in advance. 1,024 of 1,024 writes succeeded on ext4 with no space available and on XFS with 0.1 MiB available **[exp]** |
| Log write on a full filesystem | Succeeds | The log file is fully allocated and overwritten at format time |

Filesystems keep a small internal reserve for metadata changes that such writes may need **[kernel]**. The log does not depend on it, because its blocks are already written.

### 12.2 Error handling

| Error | Meaning | Reaction |
|---|---|---|
| `ENOSPC` or `EDQUOT` while creating a chunk file, also from the `fsync` of the file or of the directory | Space | Delete the partial files, set growth to 0, retry later. Not a device error: the files are new, and nobody has written to them |
| `ENOSPC` on a write to an owned chunk | The reservation was lost | PDisk error state with a specific reason; no process abort |
| `EMFILE`, `ENFILE` | Descriptor limit | Close idle files and try again for up to 5 s, on the `TFileSetOps` thread; then PDisk error state. Other requests go on (section 5.6) |
| Any other error of a file or directory sync, such as `EIO`, `EROFS` or `EINVAL` | Broken storage, read-only remount, or a filesystem that cannot sync | PDisk error state, as for a broken device. No chunk of the batch becomes READY. A failed sync is never retried: Linux can report success for the next call although data was lost **[kernel]** |
| `EIO` or `EROFS` elsewhere | Broken storage or read-only remount | PDisk error state |
| Any error while formatting | | Failed format. The metadata stays in `unformatted` (section 11.4) |
| Log pool at its highest occupancy | VDisks do not cut the log | Log writes get `OUT_OF_SPACE`, as today. No process abort, and a restart works (section 7.1) |
| A chunk file disappears at runtime | External interference | PDisk error state with the file name, once it is noticed (section 12.3) |
| Any failed check at start | Wrong directory, filesystem, permissions or lock | Open error with a reason; no process abort, no endless retry |
| Unknown errno | | PDisk error state instead of today's abort |
| The filesystem hangs, for example during `fsfreeze` | | Reservations are refused after 5 s. The existing halt detector: 60 s without progress is a device error **[code]** |

No new `TPDiskState` value is added. Sentinel, including older versions, would treat it as a bad state and might start self-heal.

### 12.3 Filesystem checks

At startup:

- The type is read from `/proc/self/mountinfo`; ext2, ext3 and ext4 share one magic number **[kernel]**.
- Rejected: anything except ext4 and XFS, mounts with write barriers disabled, and filesystems on which `O_DIRECT` does not work.
- Two PDisk directories may not contain each other. The same directory under two names is caught by the lock.

While running, `TFileSetOps` compares the directory with the expected set of files every few minutes. I/O to a file that is already open keeps working after somebody deletes the file, so the loss would otherwise stay unnoticed until the next restart. The same check looks for shared blocks, a few files at a time, and reports them as a lost reservation (section 15.4). How much it disturbs normal I/O is **[unmeasured]** (L12).

## 13. Observability

**PDisk counters**, new `fileset` group:

- READY chunks, chunks being created, size and duration of the creation batches, deletion queue.
- Waiting reservations by class; refused ones by reason (space, timeout).
- Deletion time, errors by errno, open files; number and duration of the waits for an `open`.
- Effective pool, READY minimum, log pool size and use, including the static part and the chunks taken from the restart reserve.
- `SpaceLimitedBy`: logical capacity, configured limit, directory quota, filesystem or inodes. It names the term that currently limits growth in section 8.1.

**Filesystem counters**, one group per filesystem:

- Size, available bytes, available inodes, reserve.
- Bytes used by YDB PDisks and by everything else. The second value shows a noisy neighbour.

**Other surfaces:**

- The existing PDisk sensors for total, free and used space use the effective pool (section 8.3).
- The PDisk page shows the file layout, chunk file states and the space limit in effect.
- The health check's existing space thresholds become meaningful through honest sizes. New messages: the filesystem is low because of other software, the block colour is not enabled, several fail domains of a group share a filesystem.
- `disk info <directory>` prints the layout without starting the PDisk.

Suggested alerts: `SpaceLimitedBy` is "filesystem" or "inodes"; READY below its minimum for 5 minutes; any lost reservation; reservations refused after a timeout; log pool at LIGHT_YELLOW or worse; any chunk taken from the restart reserve of the log.

## 14. Security

- Directories are created with mode 0700 and files with 0600. Wider permissions are reported at startup.
- Files are opened relative to the directory descriptor and without following symbolic links.
- `ydbd` no longer needs the `disk` group, which gives access to raw devices on the whole host. The current deployment guide requires it **[code]**.
- PDisk encryption works as today. File names, count and timestamps show how much space is used and when, but no user data.
- Shredding follows today's protocol. In builds that support it, a file with old data is also overwritten before it is deleted (section 6.7). Neither an SSD nor the filesystem guarantees that old copies are physically gone.
- In containers the directory must be a bind mount or volume. The container's own overlay filesystem is rejected.

## 15. Compatibility, migration and operations

### 15.1 API and semantic changes

| Change | Affected | Required action |
|---|---|---|
| A `TEvChunkReserve` answer can take seconds and arrive after answers to later requests | All callers in Appendix A.2 | Audit for ordering or timing assumptions (P0.6) |
| A reservation can be refused although the last answer showed enough space | Replication, full synchronization, chunk keeper | They must wait and retry instead of failing the VDisk (P0.8) |
| Total and free chunks change at runtime | `TEvCheckSpaceResult` consumers, viewer, BSC | Audit; pool changes are damped |
| `TotalSize` means physical capacity | Monitoring, scripts | Release note; logical size is a new field |
| `OUT_OF_SPACE` can occur while the logical disk is almost empty | Operators | `SpaceLimitedBy` |
| No descriptor for direct I/O | DDisk | Existing fallback; not supported for DDisk pools in v1 |
| A chunk read or write can wait until its file is open | Users of chunk I/O | None. It looks like a slower request, and it needs more chunk files than the limit of open files |

### 15.2 Changes that also affect block devices

| Change | Effect on a block-device or file-backed PDisk |
|---|---|
| Unknown or new I/O errors end in the PDisk error state (P0.1) | Replaces a process abort |
| A failed `Setup()` is an open error; `TryAgain` is retried a limited number of times (P0.1) | Replaces an abort or an endless loop |
| Used log chunks are charged as in normal operation, first to the common part, then to the static part, each up to its limit; a second attempt in `Reset()` starts clean (P0.7) | A PDisk whose log is nearly full can restart and knows its free space; nothing changes otherwise |
| Refused reservations in replication, full synchronization and chunk keeper (P0.8) | The VDisk waits instead of entering the error state |
| A log record is refused when the flush after it might not find a chunk; a start may take a log chunk that normal operation cannot take (P0.9) | Replaces a process abort and a PDisk that does not start. A full log refuses records up to one eighth of a chunk earlier |
| Formatting checks that the metadata fits and that every write succeeded (P0.10) | A format that would lose the metadata of distconf without a word now ends in an error. If the metadata does not fit, nothing has been overwritten |
| `GetFileSetControl()`, four chunk counters, size of the `OwnerSystemReserve` record as a parameter | None. The defaults give today's behaviour |

The on-disk format, the choice of chunks and the I/O path of block devices do not change.

### 15.3 Upgrade, downgrade, migration

- FileSet requires a version that supports it. An older binary cannot open a directory as a PDisk, so it reports an open error and leaves the files untouched.
- Before a downgrade, VDisks must be moved to PDisks of another type.
- Migration in either direction uses the existing operations: add new PDisks, move VDisks, remove the old PDisks.
- Formatting and enabling the feature should wait until all nodes run the new version.

### 15.4 Copying and moving files

- Files may be moved or copied only while the PDisk is stopped, and only as a whole directory.
- Tools must preserve full allocation: `cp -a --reflink=never --sparse=never`, or `tar`. Startup repairs lost reservations if there is enough space, and refuses to start otherwise.
- **On XFS, a plain `cp -a` also harms the original.** Both files then share their blocks, and the next write to a shared block needs new space. On a full filesystem, every write into the original failed with `ENOSPC` until the copy was deleted **[exp]**. Never make such a copy of a running PDisk. The next start checks and repairs the original too (section 6.6).
- Never run the original and the copy at the same time. Both would claim to be the same VDisks.
- **A copy is not a backup.** An older copy lacks writes that the group already acknowledged. If a disk is lost, obliterate the directory and let replication rebuild it. First check that enough copies of the distconf metadata remain (section 11.4). Use `ydb tools dump` or backup collections for backups.
- Snapshots of a running filesystem are not supported.

## 16. Tradeoffs

| Topic | Cost | Mitigation |
|---|---|---|
| **Extra writes on first use** | A 4 KiB synchronous write into allocated but never written space caused 3 device writes, 16 KiB and 2 flushes on ext4. Into already written space it was 2 writes, 4 KiB and 1 flush **[exp]** | The log is overwritten at format time. Data chunks mostly receive large writes. Zero fill stays an open question (Q13) |
| **Many small files** | About 2 flushes for a single created file and 9 for a batch of 8 **[exp]**; one descriptor per open file | Batches, READY pool, 32 MiB chunks |
| **Inodes** | One per existing chunk; 32,768 for 1 TiB | Free inodes are part of the space formula; READY covers short shortages |
| **Fragmentation** | `fallocate` on a nearly full filesystem returns many extents | The reserve keeps some space free; extent count is available for diagnostics |
| **Noisy neighbours** | Other software takes space or disk bandwidth | Reserve, emergency chunks and separate counters for space. No protection for bandwidth |
| **"No space" has two meanings** | Filesystem full or PDisk full | One set of colours for the system, `SpaceLimitedBy` for people |
| **Reserved space** | Log, metadata and READY chunks are taken even when idle: 1.1 to 1.2 GiB per PDisk with two VDisks | Fewer PDisks per filesystem; smaller log pool later |
| **Unused space with several PDisks** | Equal shares are safe but leave some space unused when load is uneven (section 8.1) | Weights and limits per PDisk; one PDisk per filesystem where redundancy allows it |
| **Shred builds** | Two extra chunk writes per deleted file | READY pool; only in builds with shred support |

### 16.1 Performance choices of v1

v1 takes the safe or the simple option wherever the evidence does not decide.

| Choice | v1 | What is known | **[unmeasured]** | Decided by |
|---|---|---|---|---|
| Sync mode (5.8) | `O_SYNC` for every write | `O_DSYNC` caused the same number of device writes and flushes, on loop devices without FUA **[exp]** | Latency; devices with FUA; durability of `O_DSYNC` in a power loss | Q12: L7 and L14 |
| First write into a new chunk (6.3) | `fallocate` only | 4 KiB writes: 2 flushes instead of 1; 16 instead of 4 KiB on ext4 **[exp]** | Latency; effect on a VDisk; extra bytes that a zero fill writes in practice | Q13: L8 |
| Creation batches (6.3) | Up to 8 files, one sync at a time | Flushes per batch **[exp]** | Time until READY; effect on log writes | Q14: L9 |
| Open files (5.6) | Up to 4,096 per PDisk, opened before use and never on the submit thread | A blocked submit thread stops the PDisk **[code]** | Duration of an `open`; kernel memory; time to open all files at startup | Q15: L10, L13, DR4 |
| Group commit, io_uring (5.8) | Not in v1 | A batch within one buffer is one write already **[code]** | Gain for larger batches | Later. L1 reports the batches on FileSet |

**Real SATA and NVMe devices are required before a sync mode or a zero fill can become the default.** None was available for this document: the machine has only virtual disks, and neither they nor its loop devices report FUA. Until L7 and L8 have run on such devices, the default stays `O_SYNC` and `fallocate` without zero fill, and Q12 and Q13 stay open.

For the target deployment, p99 at low load matters more than peak throughput.

## 17. Risks

| Risk | Consequence | Mitigation |
|---|---|---|
| The log pool is too small under bursts | VDisks enter the terminal error state | Test before the format is fixed (P0.3); configurable at format time |
| The per-VDisk floor is larger than measured | Little usable space on small disks | P0.3; tiny-disk settings; smaller chunks later |
| A VDisk path does not tolerate a delayed or refused reservation | Stalls, or a VDisk in the error state | P0.6, P0.8; READY pool sized so that waiting is rare |
| 12 emergency chunks are too few for compaction on a PDisk with many VDisks | A full PDisk cannot free space by itself | Test S2 with 2, 4 and 8 VDisks; the READY minimum is configurable |
| Two storage layers interact in unexpected ways | Latency spikes from filesystem journal commits | Performance smoke tests on ext4 and XFS |
| Operators put too many PDisks on one filesystem | One failure exceeds the failure model | Documentation, health check |
| Quotas are set too high | The physical limit is hit first, for all databases in the pool | Block colour as backstop, warning about overcommit |
| Correctness depends on kernel behaviour | Different results on other kernels | Fixed list of tested kernels and filesystems |
| All performance evidence comes from loop devices | v1 is slower on real devices than it could be | Safe defaults; L7 to L14 on real devices before any of them changes (section 16.1) |

## 18. Open questions

All questions of revision 3 are still open. Q12 to Q15 are new. Where a measurement decides, the question names it. If that measurement cannot be made in time, the default stays and so does the question.

| # | Question | Proposed default | Decide before |
|---|---|---|---|
| Q1 | Is a log pool of 17 chunks enough for the target load? | Yes, to be confirmed by P0.3 | Phase 2 |
| Q2 | Can chunks be 16 MiB or smaller? Mirrored groups store whole blobs of up to 10 MiB, so a 16 MiB chunk fits only one of the largest. Different sizes on one filesystem are no obstacle (section 8.1) | Stay at 32 MiB | Phase 1 |
| Q3 | Should BSC know which PDisks share a filesystem and enforce placement? | Document in v1, enforce later | Phase 5 |
| Q4 | Must several `ydbd` processes on one filesystem be supported fully? | No, use per-PDisk limits | Phase 4 |
| Q5 | Should filesystem project quotas be an official way to cap a PDisk? | Supported if present, not required. Tested only on XFS so far | Phase 4 |
| Q6 | Is HDD needed? | Not in v1 | After v1 |
| Q7 | Should a missing chunk file, or a lost reservation that cannot be repaired, stop the whole PDisk or only the affected VDisk? | Whole PDisk: simple and visible | Phase 3 |
| Q8 | Should quotas follow physical space automatically? | Later | Phase 6 |
| Q9 | Should the metadata limit of about 16 MiB per record be lower? The largest real distconf record was not measured. A record that is too large now stops the format instead of getting lost (section 11.4) | 32 MiB file | Phase 1 |
| Q10 | Can the CI environment mount small ext4 and XFS images? I could not determine this from the repository | Plan for a dedicated privileged job | Phase 0 |
| Q11 | Is an emergency reserve of 12 chunks enough with 4 or more VDisks per PDisk? | Yes, to be confirmed by S2 | Phase 4 |
| Q12 | May writes to user chunks, `log` and formatted `metadata` use `O_DSYNC`? Decided by L7 on real SATA and NVMe devices, with their FUA support recorded, and by the power-loss test L14. Shred needs its own proof: Appendix B.12 repeated with `O_DSYNC` | `O_SYNC` for every write | Phase 7, when the v1 defaults are frozen |
| Q13 | Should new chunk files be filled with zeros, always or while the PDisk is idle? Decided by L8 on real SATA and NVMe devices: latency of the first writes against the extra bytes written | No, `fallocate` only | Phase 7 |
| Q14 | How many files should a creation batch have, and should its syncs overlap? Decided by L9: time until READY and effect on log writes | At most 8 files, one sync at a time | Phase 7 |
| Q15 | Is 4,096 a good limit for open files per PDisk? Decided by L10 (wait for an `open`), L13 (memory) and DR4 (time to open all files at startup) | 4,096 | Phase 7 |

---

# Part 2. Development plan

## 1. Approach

- **Reduce the largest risks first.** Log pool size, footprint, and delayed or refused reservations are checked on existing code before the format is fixed.
- **Every phase leaves the main branch releasable.** Formatting a FileSet is behind `enable_file_set_pdisk`, which is off by default.
- **Behaviour is added in steps.** Phase 1 creates all chunk files at format time, so that the I/O layer can be tested with today's semantics. Dynamic files come in phase 3.
- **All filesystem calls go through `IFilesystemOps`.** Space exhaustion and crashes can then be simulated in ordinary unit tests.

Invasiveness describes how deeply existing code changes. Risk describes the damage a mistake could do. Neither is a time estimate.

```
P0 ──► P1 ──► P2 ──► P3 ──► P4 ──► P6 ──► P7
        │                    │             ▲
        └────────────► P5 ◄──┘             │
                       └───────────────────┘
```

P5 can start after P1. Its functional tests for a full filesystem (S1 to S4) need the space broker from P4.

## 2. Phases

### Phase 0. Prerequisites and early risk checks

| ID | Work item | Components | Invasiveness | Risk |
|---|---|---|---|---|
| P0.1 | I/O errors never abort the process or loop forever. Map `ENOSPC`, `EDQUOT`, `EROFS`, `EFBIG`; unknown values become a device error. Both backends in `aio_linux.cpp`: libaio, and io_uring, which maps only `ENOSPC` today. In `TRealBlockDevice::Initialize()`, every failed `Setup()` is an open error with a reason, and `TryAgain` is limited | `ydb/library/pdisk_io/aio_linux.cpp`, `aio.h`, `blobstorage_pdisk_blockdevice_async.cpp` | Low | Medium: affects all PDisks |
| P0.2 | `IFilesystemOps` with a Linux implementation and a test double that models capacity, inodes, directory quotas, delayed freeing, errors and loss of unsynced changes. Every call returns its `errno`; file and directory syncs call `fsync` directly, not the helpers of `util` (section 6.3 of the specification). The double can fail each call with any `errno` | `ydb/library/pdisk_io` | Low | Low |
| P0.3 | Measure log use, per-VDisk floor and overhead on current code. Use a file-backed PDisk with `EnablePDiskLogForSmallDisks` and a small `MaxCommonLogChunksSSD`. The logical size must be above 200 GiB, because below it the configured value is interpolated | Measurement only | None | Low |
| P0.4 | Test environment with small ext4 and XFS filesystems; answer Q10 | CI, test harness | Low | Low |
| P0.5 | Fix a 32-bit overflow in `TPDisk::TrimAllUntrimmedChunks` (see below) | `blobstorage_pdisk_impl.cpp` | Low | Low |
| P0.6 | Audit all users of chunk reservation and space reports for ordering, timing and "total never changes" assumptions. Appendix A.2 is a first pass for reservations | VDisk, DDisk, incrhuge, BSC | None | Medium |
| P0.7 | Restart with a nearly full log, when the log has its own pool: charge used chunks to the common part first, then to the static part, each up to its limit in normal operation, and the rest to the restart reserve; clear the shared quota before a second attempt (see below) | `TChunkTracker::Reset` | Low | Medium: startup of all PDisks with a separate log |
| P0.8 | A refused reservation must not end in the VDisk error state: replication, full synchronization and the chunk keeper wait and ask again. The retry needs a pause; the user of the chunk keeper repeats failed requests at once today. Not included: the incremental huge-blob keeper (`incrhuge`), because VDisks do not use it (Appendix A.2) | `vdisk/repl`, `vdisk/syncer`, `vdisk/chunk_keeper`, `vdisk/synclog/phantom_flag_storage` | Low to medium | Medium: affects all VDisks |
| P0.9 | A full log pool must neither abort the process nor prevent a start: the margin at the end of the last chunk, and the restart reserve for a log with its own pool (rules 2 to 4 of section 7.1 of the specification; see below) | `TPDisk::LogWrite`, `PreallocateLogChunks`, `AllocateLogChunks`, `InitCommonLogger`, `LogNonceJump`, `TChunkTracker` | Low to medium | Medium: log path of all PDisks |
| P0.10 | Formatting must not lose metadata without an error: check before the first write that it fits, return write errors to `WriteDiskFormat`, and fail the format if a write failed (see below) | `WriteDiskFormat`, `WriteMetadataSync`, `PwriteSync` and `TCompletionSignal` | Low | Medium: formatting of all PDisks |
| P0.11 | Compare sync modes (L7), first writes (L8) and creation batches (L9) with a small stand-alone program on real SATA and NVMe devices, and record their FUA support. This needs no FileSet code. If no such devices are available, note that and go on: the defaults stay as they are | Measurement only | None | Low |

P0.5 and P0.7 to P0.10 were found while reading the code. They exist today, are independent of this feature, and deserve their own bug fixes:

- **P0.5.** The function computes `idx * Format.ChunkSize` from two 32-bit values, so offsets above 4 GiB wrap around and the wrong area would be trimmed. It runs only with `TrimEntireDeviceOnStartup`, which is off by default.
- **P0.7.** Two faults in `TChunkTracker::Reset()`. A PDisk whose log uses the static part cannot restart. And if the first attempt fails, the second one counts the chunks of all VDisks twice: the PDisk then reports too little free space, or does not start if about half of the pool is in use. Shown with the original tracker code in a stand-alone program (Appendix B.8), not on a running PDisk. The first step is a test that reproduces both on a PDisk.
- **P0.8.** Found by reading the code, not reproduced. On a block device it needs a PDisk that is almost full before replication or synchronization starts.
- **P0.9.** `LogFlush()` needs a new log chunk if a batch ends in the last usable sector of a chunk. If the pool has none left, the process aborts. A start has the same need and fails. Both were found by reading the code and reached in a model of the log (Appendix B.13), not on a running PDisk. With today's rules, a full log ended in the abort in up to 25 of 200 model runs; in the others the record was refused properly. The first step is a test that reproduces both on a PDisk.
- **P0.10.** Found by reading the code, not reproduced. The result of `WriteMetadataSync()` is ignored, and `TCompletionSignal` signals success and failure alike, so `PwriteSync()` cannot report an error. On a block device the metadata still exists only in memory for a while during formatting; closing that gap would need a different layout and is not part of this item.

**Done when:**

- A file-backed PDisk on a full filesystem goes into the error state, and `ydbd` keeps running. A PDisk file on a filesystem without `O_DIRECT` gives an open error.
- P0.3 has produced log pool, floor and overhead numbers for 1, 2 and 4 VDisks per PDisk, and section 7.1 of the specification is confirmed or corrected.
- The audit lists every caller with a verdict.
- A VDisk whose reservation is refused stays READY and continues when space returns.
- A PDisk with a full log pool refuses log writes instead of aborting, and restarts from its highest log occupancy with every possible recovered position.
- A format whose metadata does not fit changes nothing on the disk, and a failed metadata write makes the format fail.
- P0.11 has produced its numbers, or the missing devices are recorded.

### Phase 1. File backend with all chunks created in advance

Depends on P0.1, P0.2, P0.10, and the answers to Q2 and Q9.

| ID | Work item | Components | Invasiveness | Risk |
|---|---|---|---|---|
| P1.1 | `TAsyncIoContextFileSet`: address translation in all modes, open files with their limit, `sync_mode` | `ydb/library/pdisk_io` | Low, new code | Medium |
| P1.2 | Format flag and layout record in every function listed in section 5.3 of the specification, including re-encryption; the states of a directory and formatting in the order of section 11.4, with every write checked | `blobstorage_pdisk_data.h`, `blobstorage_pdisk_tools.*`, `blobstorage_pdisk_actor.cpp`, `WriteDiskFormat`, `ReadChunk0Format`, `WriteApplyFormatRecord` | Medium | High: on-disk format |
| P1.3 | Metadata before formatting in `unformatted`: size from `GetUnformattedSize()` instead of `DetectFileParameters()`. While formatting: check that it fits, write the new copy, read it back, and only at the end delete the old one | `blobstorage_pdisk_impl_metadata.cpp`, `WriteDiskFormat` | Medium | Medium |
| P1.4 | Startup checks: lock on the directory, filesystem type, mount options, `O_DIRECT`, missing mount | PDisk actor, `ydb/library/pdisk_io` | Low | Low |
| P1.5 | `obliterate`, `format` and `info` for directories; `pdisktool` | `ydb/core/driver_lib/cli_utils/cli_cmds_disk.cpp`, `cli_cmds_format_info.cpp`, `ydb/tools/pdisktool` | Low | Low |
| P1.6 | Make the PDisk unit-test context configurable by backend | `ydb/core/blobstorage/pdisk/ut` | Low | Low |
| P1.7 | Control path: `IFileSetControl`, `GetFileSetControl()` in `IAsyncIoContext` and `IBlockDevice`, `SetLayout()`, references per request, error reason in the PDisk state. Chunks are pinned before a request is queued; the `TFileSetOps` thread, with opening files as its first task (section 5.6) | `aio.h`, `blobstorage_pdisk_blockdevice.h`, `blobstorage_pdisk_blockdevice_async.cpp`, `TPDisk::Initialize`, `TPDisk::PreprocessRequest` | Medium | Medium: shared interfaces |

**Done when:**

- The PDisk unit tests that apply pass on a FileSet with all chunks created in advance, with one and with two system chunks.
- `TPDiskFIT` passes on FileSet.
- A key rotation keeps the layout record.
- The format record of a newly formatted block-device PDisk has the same size and layout as before the change.
- A crash at any step of the first format, and metadata that does not fit, leave a readable copy of the metadata.
- No filesystem call runs on the submit thread. With fewer allowed open files than chunks, log writes do not wait for an `open`.

### Phase 2. Separate service areas

Depends on phase 1, P0.7, P0.9 and the answer to Q1.

| ID | Work item | Components | Invasiveness | Risk |
|---|---|---|---|---|
| P2.1 | Separate free lists for log and data, chosen by index range | `TKeeper`, its callers | Medium | High: allocation core |
| P2.2 | Fixed log pool from the layout record; static part of at least 3 chunks, always set aside; restart reserve from the free log list (section 7.1); quota records of section 7.2, including metadata and the size of `OwnerSystemReserve` | `InitializeKeeperLogParams`, `TChunkTracker::Reset`, `TKeeperParams`, `AllocateLogChunks` | Medium | High |
| P2.3 | Metadata in its fixed range, configurable size | `InitFormattedMetadata` | Low | Low |
| P2.4 | Four free-chunk counters; every user moved to the right one (section 7.4) | `TKeeper`, `TPDisk`, `TPDiskMon::UpdateStats`, compaction arbiter | Medium | Medium |

**Done when:**

- With the user pool exhausted, log writes succeed and the log colour is unchanged.
- With the log pool full, user chunks are untouched.
- `Reset()` accepts any number of used log chunks from 0 to `L`, with and without static VDisks, and counts every chunk once.
- A PDisk restarts from the highest log occupancy of section 7.1, for every recovered position including the last usable sector and the end of the chunk, and also many times in a row. Afterwards its VDisks can cut the log.
- After the ordinary log writes of dynamic VDisks are refused, a static VDisk still gets a log chunk.

### Phase 3. Chunk files on demand

Depends on phase 2, the P0.6 audit, P0.8 and the answer to Q7.

| ID | Work item | Components | Invasiveness | Risk |
|---|---|---|---|---|
| P3.1 | READY and ABSENT states and lists | `TChunkState`, `TKeeper` | Medium | High |
| P3.2 | `TFileSetOps`: create in batches in the order of section 6.3, delete, scan. A chunk becomes READY only after both syncs returned 0. Files are attached and open before use, and detached, drained and closed before deletion. `create_parallel_syncs` and `chunk_prepare` for L8 and L9 | New code, `IFileSetControl` | Medium | High: use after close |
| P3.3 | Waiting reservations: charge at admission, classes, limits per class, all answers of section 6.4. The admission check is one function, so that P4.2 can call it again | `TPDisk::AllocateChunkForOwner`, `TPDisk::ChunkReserve`, `TPDisk::Update`, `TKeeper` | Medium | High |
| P3.4 | Implicit allocation from READY only; chunk locks | `TPDisk::PreprocessRequest`, `LockChunksForOwner` | Low | Medium |
| P3.5 | File deletion on every release path | `ReturnChunkToFreeList` and callers | Medium | High: possible data loss |
| P3.6 | Startup reconciliation as a new initialization phase: chunk files and fixed files, holes and shared blocks, repair, read-only mode | Recovery path, `IFilesystemOps` | Medium | High |
| P3.7 | Shred builds: both free lists; WIPING with two durable passes before deletion, also for files left over at start; clean ABSENT chunks | `GetUnshreddedFreeChunk`, `ProgressShredState`, `TFileSetOps`, startup reconciliation | Low | Medium |

**Done when:**

- Crash injection at every step of creation and deletion never loses a committed chunk.
- A failed sync of a chunk file or of the directory, with any `errno`, never leads to a READY chunk.
- The space used matches chunks in use + READY + fixed files.
- No filesystem call runs on the PDisk thread, on the submit thread or under `StateMutex`.
- Every reservation gets at most one answer under random load, owner removal and PDisk stop.
- The `ShredPDisk` suite finishes on a FileSet. In shred builds, no dirty file is deleted before both passes are on disk, also after a crash.

### Phase 4. Shared filesystem

Depends on phase 3 and the answers to Q4, Q5 and Q11.

| ID | Work item | Components | Invasiveness | Risk |
|---|---|---|---|---|
| P4.1 | `TFilesystemSpaceBroker` with the formula of section 8.1: one budget in bytes and one in files, chunk size per PDisk, directory quotas, inodes, limits, weights, files being created, differences that never go below zero, fallback if `statvfs` fails on the mount point | New code, NodeWarden | Low | Medium |
| P4.2 | Runtime pool limit with the full sequence and the damping of section 8.2. When the pool shrinks, the charges of the waiting reservations are released, the limits change, and each reservation runs through the admission check of P3.3 again | `TChunkTracker`, `TPDisk::Update` | Low to medium | Medium |
| P4.3 | Emergency reserve: fixed colour floors, READY minimum, and a system reserve of at least 3 for FileSet at both call sites of `SetAllocationReserves()` (section 6.2) | `TKeeperParams`, `TFileSetOps`, `TPDisk::AllocateChunkForOwner`, `TPDisk::UpdateCompactionArbiter` | Low | Medium |
| P4.4 | Reported sizes and sensors | `TPDisk::WhiteboardReport`, `TPDiskMon`, protos | Low | Medium |
| P4.5 | Startup order: broker and first `statvfs` before `Keeper.Reset()` | Recovery path | Low | Medium |

**Done when:**

- With three PDisks on one filesystem, also with different chunk sizes, the sum of their promises never exceeds the free space minus the reserve.
- After a shrink, every reservation that still waits would also be admitted if it arrived now.
- A directory quota or a limit on one PDisk does not reduce the space of the others.
- Filling the filesystem from outside causes no crash, no PDisk or VDisk error state and no self-heal. User writes stop with at least 13 READY chunks left, compaction frees space, and after a cleanup writes resume without a restart.
- A PDisk starts on a full filesystem with any number of READY chunks, including none.

### Phase 5. Configuration and tools

Depends on phase 1 and the answer to Q3; functional tests S1 to S4 also need phase 4. Settings that belong to phases 2 to 4 are added with those phases.

| ID | Work item | Components | Invasiveness | Risk |
|---|---|---|---|---|
| P5.1 | `TFileSetConfig`, feature flag with the rules of section 11.3, immediate controls | `blobstorage_pdisk_config.proto`, `feature_flags.proto`, `config.proto`, C++ `TPDiskConfig`, NodeWarden | Low | Low |
| P5.2 | No slot inference and no type guessing for directories | `node_warden_pdisk.cpp`, `RetrieveDeviceType` | Low | Low |
| P5.3 | YAML validation with clear errors, including `expected_slot_size`, `max_slots` and a `log_pool_chunks` below 8 | `ydb/library/yaml_config`, `ydb/tools/cfg` | Low | Low |
| P5.4 | Static group and distconf bootstrap on FileSet | NodeWarden, distconf | Low | Medium |
| P5.5 | FileSet option in the test harness and `local_ydb` | `ydb/tests/library/harness`, `ydb/public/tools` | Low | Low |

**Done when:** a cluster with configuration V1 and one with V2 start from prepared directories, create a database, and survive a rolling restart, also with the flag turned off after formatting.

### Phase 6. Quotas and observability

Depends on phase 4. P6.3 also needs the numbers from P0.3.

| ID | Work item | Components | Invasiveness | Risk |
|---|---|---|---|---|
| P6.1 | Counters, PDisk page, `SpaceLimitedBy` | `blobstorage_pdisk_mon.*`, `blobstorage_pdisk_impl_http.cpp`, `node_whiteboard.proto` | Low | Low |
| P6.2 | Health-check messages | `ydb/core/health_check` | Low | Low |
| P6.3 | Quota calculator for normal operation and long outages; overcommit warning | `ydb/apps/dstool` | Low | Low |

**Done when:** an operator can tell from the health check and one page why space is limited, and the calculator reproduces the examples in section 10.3 of the specification.

### Phase 7. Hardening and release

Depends on all other phases.

| ID | Work item |
|---|---|
| P7.1 | Failure-injection and stability tests, including a nemesis that fills a filesystem |
| P7.2 | Performance tests L1 to L13 and the power-loss test L14; freeze the v1 defaults. Q12 to Q15 are answered from the results. Where a device or a result is missing, the safe default stays and the question remains open |
| P7.3 | Documentation: requirements, deployment, sizing and quotas (including long outages and the ext4 root reserve), "disk is full" guide, copying rules, glossary |
| P7.4 | Compatibility tests; release notes |

**Done when:** all v1 tests in Part 3 pass and the exit criteria there are met.

**Rollout:** flag off → internal test clusters → opt-in preview for new clusters → general availability for the documented configurations. The flag guards formatting only. Existing FileSets open with the flag on or off, so turning it off stops new FileSets but never blocks access to data.

## 3. Where the difficulty is

| Component | Depth of change | Comment |
|---|---|---|
| Allocation and recovery in `TPDisk` | High | Phases 2 and 3; needs review by PDisk maintainers |
| On-disk format | Medium | Small, but permanent |
| I/O library and block device | Medium | Mostly new code; one new control interface, plus errors that no longer abort |
| Quota tracker | Medium | Reuses runtime resizing; new startup accounting |
| VDisk | Low to medium | P0.8 only; further changes depend on the P0.6 audit |
| NodeWarden, configuration, tools | Low | Follows existing patterns |
| DSProxy, BSC | None planned | Depends on the P0.6 audit |

## 4. Later improvements

- Smaller log pool through separate colour thresholds; smaller chunks.
- Placement in BSC that knows about filesystems.
- Coordination between several `ydbd` processes.
- Automatic quotas.
- Changing logical capacity and log pool size online.
- Group commit: write without a sync flag and call `fdatasync` once per batch (section 5.8 of the specification).
- An io_uring backend, also with registered files; direct I/O for DDisk.
- HDD profile.
- Service files on a different filesystem than data files.

---

# Part 3. Test plan

## 1. Strategy

Most tests run without a real full disk. The `IFilesystemOps` test double models capacity, errors and power loss, and gives repeatable results. A smaller set runs on real ext4 and XFS, because only they show what the kernel does.

| Level | Runs on | Purpose |
|---|---|---|
| Unit | Test double, `SectorMap` | Logic, all error branches |
| PDisk integration | Real directory; small real filesystems | I/O path, recovery |
| BlobStorage integration | Real PDisk and VDisk, several nodes in one process | Colours, groups, compaction |
| Functional | `ydbd` cluster from the Python harness | Configuration, SQL, quotas, operations |
| Stability | Long-running cluster with nemesis | Combined failures |

### 1.1 Infrastructure to build

| ID | What | Notes |
|---|---|---|
| T1 | Backend parameter in `TActorTestContext`: SectorMap, file, FileSet | Existing PDisk tests then run on FileSet |
| T2 | `IFilesystemOps` test double | Includes "crash" (drops everything not synced), inodes, directory quotas and shared blocks. Every call, also each sync, can fail with any `errno`, and `open` can be delayed |
| T3 | Small ext4 and XFS filesystems | Loop mounts need root, so probably a separate job (Q10) |
| T4 | FileSet option in the Python harness | `kikimr_config.py` already creates file-backed PDisks |
| T5 | Test hook that sets the free space seen by the broker | Lets functional tests run without T3 |
| T6 | Nemesis that fills and empties a filesystem | `ydb/tests/tools/nemesis/library/disk.py` |
| T7 | Machines with real SATA and NVMe devices, with and without FUA if possible, whose power can be cut | For L7 to L14. None was available for this document |

- The mock PDisk used by most of `ut_blobstorage` does not exercise this feature. Relevant tests need the real PDisk, as in `pdisk_subsystem_ut.cpp`. The exception is I15: existing tests such as `huge_space_admission.cpp` already refuse reservations there.
- Test directories must support `O_DIRECT`. ramfs does not; tmpfs does on the kernel used here **[exp]**, but not on older kernels **[kernel]**. A test on an unsuitable filesystem must fail with a clear message, not hang (P0.1).

## 2. Test cases

All cases are required for v1. "P" is the phase that delivers the test. The only exceptions are the comparisons L7 and L8, and L14 for `O_DSYNC`. They need the devices of T7. Without them, v1 ships with `O_SYNC` and without zero fill, and Q12 and Q13 stay open.

Short paths: `pdisk/`, `vdisk/`, `nodewarden/` and all `ut_*` directories are in `ydb/core/blobstorage/`, `synclog/` is in `vdisk/`, `pdisk_io/` is in `ydb/library/`, and `bscontroller/` is in `ydb/core/mind/`.

### 2.1 Unit tests

New files in `ydb/library/pdisk_io/ut` and `ydb/core/blobstorage/pdisk/ut`.

| ID | Test | Expected result | P |
|---|---|---|---|
| U1 | Address translation at every file boundary, in all modes, with one and with three system chunks | Correct file and offset. A request that crosses a chunk boundary inside `system`, `metadata` or `log` works. A request that leaves its file or its data chunk is rejected | 1 |
| U2 | Limit of open files reached with I/O in flight; detach with I/O in flight; requests for closed files, whose `open` is delayed, mixed with requests for open files and flushes | No file closed while in use; `onClosed` is called once, after the last request. Requests of one chunk keep their order. Flushes and requests for open files do not wait for the `open`. `Submit()` makes no filesystem call | 1, 3 |
| U3 | Layout record: write, read, re-encrypt, one or two damaged replicas, unknown version, flag without record | Recovered or clearly rejected; never reformatted | 1 |
| U4 | Format record of a block-device PDisk before and after the change | Same size and layout | 1 |
| U5 | Every errno from every call, including `Setup()` and opening a file for a waiting request | Reaction as in specification section 12.2; never an abort or an endless loop | 0, 1 |
| U6 | Log and data lists | No chunk ever moves between them | 2 |
| U7 | Log pool of 8 to 64 chunks at all fill levels (`TColorLimitsTest`, `TChunkTrackerTest`), with and without static VDisks | Colours match Appendix C. When ordinary log writes of dynamic VDisks are refused, one of a static VDisk still gets a chunk | 2 |
| U8 | Creation fails at each step, for one file of a batch and for the directory sync | No leftover file, space returned to the broker, next attempt after a pause. The other files of the batch become READY, unless the directory sync failed | 3, 4 |
| U9 | Runtime pool limit: shrink to the current use, grow, with static and dynamic owners, also while reservations wait. Include shrinks after which a waiting request keeps enough chunks for the table of specification section 6.2, but falls to or below a colour boundary, its personal quota or the static reserve of another owner | Pool never below use, and the free count never negative. After every change, colours, headroom, static reserve and colour-border occupancy equal those of a fresh tracker with the same limit, the same chunks and the reservations that were kept. A growing pool refuses nothing | 4 |
| U10 | Broker with 1 to 8 PDisks: chunk sizes of 16, 32 and 64 MiB mixed, weights, limits below and above current use, directory quotas, inodes, reserve, batches being created. Also: reserve larger than the free space, fewer than 1,024 inodes, `physical_limit` below the fixed files; `statvfs` fails on the mount point or on one directory | The sum of growth never exceeds `A_bytes` in bytes or `A_files` in files; no PDisk above its `cap`; the share of a capped PDisk goes to the others; no change of the pool while a batch is created. In the extreme cases, growth is 0 and never a huge number; without the mount point, the largest value of the readable directories is used | 4 |
| U11 | Reconciliation table, one test per row, normal, read-only and shred build | Action as in specification section 6.6; nothing changes in read-only mode; in a shred build, free files are overwritten before they are deleted | 3 |
| U12 | Quota calculator | Reproduces the examples in specification section 10.3, with R = 3 and R = 6 | 6 |
| U13 | `Reset()` with 0 to `L` used log chunks, 0 to 20 READY chunks and no growth; the same log test with block-device settings | Always succeeds; the use of both log parts and of the restart reserve adds up, the log colours are those from before the restart, and user chunks are counted once. This test does not replace I18 | 0, 2 |
| U14 | Reservation queue under random load, pool changes, timeouts, owner removal (Appendix B.11 as a starting point). The pool changes include shrinks that leave a waiting user write at or below PRE_ORANGE | One answer per request; no grant below its limit; after a shrink, every request that still waits passes the admission check behind the ones ahead of it; no overtaking inside a class; the charge returns to zero | 3, 4 |
| U15 | Pool damping: free space moves by 1 chunk back and forth, or falls and rises slowly | No change for the first; bounded number of changes for the second | 4 |
| U16 | A waiting reservation is checked again after a shrink, one case each for the colour of the pool against `RefuseAtColor`, personal quota, static reserve and headroom (Appendix B.14). First case: pool of 768 chunks, 491 in use, 13 READY, one ordinary user write for 1 chunk waits, pool shrinks to 510 | Refused with `OUT_OF_SPACE`, and its charge is returned. In the first case 19 chunks are free afterwards, and PRE_ORANGE starts at 25 | 4 |
| U17 | The `fsync` of a chunk file and the `fsync` of the directory fail with `EROFS`, `EINVAL`, `EIO`, `ENOSPC` and `EDQUOT`, one at a time; the other call succeeds | The chunk does not become READY and is not handed out. `ENOSPC` and `EDQUOT`: file deleted, growth 0, no device error. The others: PDisk error state, no second `fsync` | 3 |
| U18 | Log pool of 8 to 64 chunks, and 200 + 70 as on a block device: random log records, flushes, cuts and restarts at every sector position (Appendix B.13 as a starting point) | `LogFlush()` always gets its chunk; log writes never exceed the highest occupancy of specification section 7.1; one restart takes at most one chunk; freed chunks refill the restart reserve first; a restart does not change the colours | 0, 2 |

### 2.2 PDisk and VDisk integration

| ID | Test | Expected result | Where | P |
|---|---|---|---|---|
| I1 | Existing PDisk suites on FileSet: `TPDiskTest`, `TYardTest`, `TPDiskRaces`, `TPDiskLogRestart`, `ReadOnlyPDisk` | Pass; exclusions are listed with a reason | `pdisk/ut` | 1–3 |
| I2 | Reserve, write, commit, delete in a loop | File count returns to fixed + READY | `pdisk/ut` | 3 |
| I3 | Reservation waits for a file; owner re-initialized or removed, PDisk stopped, timeout, or space lost while waiting | The answer from specification section 6.4; no leaked chunk or charge | `pdisk/ut` | 3 |
| I4 | Implicit allocation with 4 and with 3 READY chunks left and no growth | Succeeds with 4. With 3: `OUT_OF_SPACE`; the sync log continues | `synclog/ut_real_pdisk` | 3 |
| I5 | Chunk deleted while reads are in flight | Reads finish; file deleted afterwards | `pdisk/ut` | 3 |
| I6 | VDisk compaction, huge blobs, replication | Same results as on a file-backed PDisk | `ut_vdisk`, `ut_vdisk_io` | 3 |
| I7 | Metadata before, during and after formatting: with a `metadata_size` smaller and larger than `unformatted`, with a record that does not fit, and with a crash or a failed write at every step of the format | Never lost. After each case, one complete copy can be read, the old one or the new one | `pdisk/ut` | 1 |
| I8 | Shred build: `ShredPDisk` suite, with a full READY pool, dirty log chunks, and a crash before WIPING, during each of its passes, and before and after the deletion | Dirty READY and log chunks are overwritten in place. Both passes are on disk before a file is deleted. After a crash, a leftover file is wiped from the beginning or stays READY and dirty; it is never just deleted. Shredding always finishes | `ShredPDisk` | 3 |
| I9 | Write bursts with 1, 2, 4 and 8 VDisks and the default log pool | No log write is refused; log colour returns to GREEN | `ut_vdisk` with a real PDisk | 2 |
| I10 | Key rotation of a formatted FileSet with data | Layout record and data intact | `pdisk/ut` | 1 |
| I11 | Start in read-only mode after a crash that left unused, incomplete and unallocated files | The directory is byte for byte unchanged; reads work | `pdisk/ut` | 3 |
| I12 | Logical size that needs two system chunks: format, write until the SysLog wraps, restart, `disk info` | Works | `pdisk/ut` | 1 |
| I13 | Compactions wait in the arbiter while the pool shrinks and grows | No compaction is granted space that does not exist; waiting ones start after growth | `pdisk/ut` | 4 |
| I14 | `TestChunkLock`, `ChunkLockIsAllOrNothing` on FileSet, for an owner and for the log | Owner locks take READY chunks and never wait; log locks take log chunks | `pdisk/ut` | 3 |
| I15 | Reservation refused during replication, full synchronization and for the chunk keeper; space returns | VDisk stays READY, no busy loop, work continues | `ut_blobstorage` with the mock PDisk | 0 |
| I16 | Static VDisk created and removed on a running PDisk under log pressure, while ordinary log writes of dynamic VDisks are refused | Its ordinary log writes can use the static part at once | `pdisk/ut` | 2 |
| I17 | Filesystem full: take one chunk at a time as user write, recovery, compaction and sync log, with the control `SystemReserveChunks` at 0 (default), 3 and 10 | With 0 and 3: 13, 8, 3 and 3 chunks are left. With 10: 15, 15, 3 and 3 | `pdisk/ut` | 4 |
| I18 | Fill the log to the highest occupancy of specification section 7.1 (14 of 17 chunks), then restart. Recovered positions: at the margin; in the last usable sector; at the end of the chunk, with the reference to the next chunk lost; at the beginning of a new chunk. Then 2,000 restarts in a row, and once more with VDisks that write after every restart | Every start succeeds and takes at most one chunk. Afterwards the VDisks can write the records that let the log be cut, the reserve is refilled, and the colour returns to GREEN. The same with block-device settings | `pdisk/ut` | 0, 2 |
| I19 | Power loss after every filesystem call and every device write of the first format; a failed metadata write; a metadata record larger than half of the slots | The previous metadata is still readable, or the new copy is complete. If the record does not fit, the directory is byte for byte unchanged. No final format record after a failed write. The next start formats successfully with the same metadata | `pdisk/ut` (T2) | 1 |

### 2.3 Functional tests

New file `ydb/tests/functional/blobstorage/test_fileset_pdisk.py` unless noted.

| ID | Test | Expected result | P |
|---|---|---|---|
| F1 | Bootstrap with configuration V1 and V2 from prepared directories | Database usable | 5 |
| F2 | Directory not prepared, missing, with a wrong owner, with symbolic links instead of files, on an unsupported filesystem, or without `O_DIRECT` | Clear error within seconds, nothing formatted, other PDisks run | 5 |
| F3 | `obliterate`, `format`, `info` on empty, foreign, prepared, half-formatted, formatted, half-obliterated and running directories, and on one with `lost+found` | Refused where it would destroy foreign or live data. Otherwise old files are gone, and the space is free. A half-obliterated directory is an open error until the command is repeated | 1 |
| F4 | Rolling restart under load | No errors beyond a normal restart | 5 |
| F5 | Move a VDisk between block-device and FileSet PDisks, both ways | Data intact | 5 |
| F6 | PDisk lost; replace and replicate (`test_self_heal.py`) | Redundancy restored | 5 |
| F7 | Copy a stopped PDisk with the recommended and with the default `cp` options, then start it | Works; lost reservations are repaired | 7 |
| F8 | Metadata commands of the CLI on a prepared and on a formatted directory (`ydb/tests/functional/config/test_pdisk_metadata_cli.py`). Also the procedure of specification section 11.4 on a cluster with one node: read, `obliterate`, write, start | Same result as for a file. The cluster starts with its old configuration | 5 |
| F9 | Flag off: existing FileSet, prepared directory, metadata access. Then turn the flag on and restart the PDisk | The first opens with a warning, the second is not formatted and reports the reason, the third works. After the restart, the second is formatted | 5 |

### 2.4 Failure injection

| ID | Test | Expected result | Where | P |
|---|---|---|---|---|
| X1 | `EIO` on read, write, `fsync`, delete | PDisk error state; other PDisks unaffected | `TPDiskFailureInjection` | 3 |
| X2 | Filesystem remounted read-only | PDisk error state, reason visible | T3 | 7 |
| X3 | Chunk file, `system`, `metadata` or `log` deleted or truncated while stopped; or a chunk file replaced by that of another chunk | Deleted or truncated: explicit error at start, no repair with empty data. Replaced: hash errors on read, handled like damaged sectors | `pdisk/ut` | 3 |
| X4 | Chunk file deleted while running: open, and closed because of a low limit of open files | Open: the periodic check finds it. Not open: the next request finds it. PDisk error state with the file name; group keeps serving | `pdisk/ut`, functional | 3, 7 |
| X5 | Descriptor limit of the process reached for less and for more than 5 s | Only requests for closed files wait, log writes go on, no failure; then PDisk error state, no abort | T2 | 3 |
| X6 | Filesystem frozen for 30 s and for 90 s | 30 s: recovers. 90 s: device error, recovers after PDisk restart | T3 | 7 |
| X7 | Underlying device removed | All PDisks on it fail; group within its failure model keeps serving | T3 | 7 |
| X8 | Device fails while deletions wait for their last request | PDisk stops cleanly; the next start handles the files | `pdisk/ut` | 3 |
| X9 | Reflink copy of the directory made while the PDisk runs on XFS | The periodic check reports lost reservations; after a restart they are repaired | T3 | 7 |

### 2.5 Space exhaustion

S1 to S4 run twice: with the test double in `pdisk/ut`, and as a functional test with a real database, using T5 or T3. The functional version needs phases 4 and 5.

| ID | Test | Expected result | Where | P |
|---|---|---|---|---|
| S1 | Fill the filesystem from outside while the logical disk is almost empty, and keep writing. Also with only 10 chunks in use | User writes stop with at least 13 READY chunks left; no crash, no error state of PDisk or VDisk, no self-heal; `SpaceLimitedBy` = filesystem | `pdisk/ut`, functional | 4, 5 |
| S2 | Continue S1 with 2, 4 and 8 VDisks: delete data and compact, while replication and synchronization ask for space as well | Compaction runs from the emergency reserve; space is freed | `pdisk/ut`, functional | 4, 5 |
| S3 | Continue S1: free the filesystem | Writes resume without a restart | `pdisk/ut`, functional | 4, 5 |
| S4 | Restart in state S1, and with the emergency reserve used up | Starts and serves reads, instead of today's crash loop | `pdisk/ut`, functional | 4, 5 |
| S5 | Fill with YDB data only | YELLOW, then PRE_ORANGE; existing colour rules hold | `ut_blobstorage` (`OutOfSpace`), real PDisk | 4 |
| S6 | Log pool pressure from a VDisk that does not cut its log | Other VDisks continue as far as today's rules allow; user chunks untouched | `pdisk/ut` | 2 |
| S7 | Inodes exhausted, bytes free: for the whole filesystem, and by an inode quota on one directory | Same as S1 with `SpaceLimitedBy` = inodes. With a quota, only this PDisk is limited | `pdisk/ut` (T2), T3 | 4, 7 |
| S8 | Filesystem fills exactly during a batch of creations | No leaked partial files; no chunk handed out without space; waiting requests refused once | `pdisk/ut` | 4 |
| S9 | Filesystem enlarged online | Pool grows to at most the logical capacity | `pdisk/ut`, T3 | 4 |
| S10 | Restart with a lost reservation on a full filesystem | Does not start; the message names the file and the missing bytes; starts after space was freed | `pdisk/ut`, T3 | 3, 7 |

### 2.6 Several PDisks on one filesystem

| ID | Test | Expected result | Where | P |
|---|---|---|---|---|
| M1 | 3 PDisks grow at the same time to exhaustion | Each gets its share; no write to an owned chunk fails with `ENOSPC` | `pdisk/ut` | 4 |
| M2 | One busy and two idle PDisks | The busy one can use most of the free space; the sum of available sizes stays within the real free space plus READY files | `pdisk/ut` | 4 |
| M3 | One PDisk stops, starts or is formatted | Shares recalculated; others keep running | `pdisk/ut` | 4 |
| M4 | 3-node `mirror-3-dc`, 3 PDisks per filesystem; lose one filesystem | Database stays available | Functional, T3 | 7 |
| M5 | VDisk moved within one filesystem that lacks space for two copies | Replication waits, the VDisk is not in the error state; no data loss; resumes when space appears | `ut_blobstorage` (`SpaceCheckForDiskReassign`), real PDisk | 7 |
| M6 | Two `ydbd` processes on one filesystem with limits set | No data loss; warnings appear in time | Functional, T3 | 7 |
| M7 | XFS project quota on the directory of one of two PDisks | This PDisk grows to its quota (`SpaceLimitedBy` = directory quota); the other one can use the rest of the filesystem | T2, T3 | 4, 7 |
| M8 | `physical_limit` on one of two PDisks, also lowered below its current use | Limited PDisk stops growing and loses nothing; the other one receives the rest | `pdisk/ut` | 4 |
| M9 | Two PDisks with chunks of 16 and 32 MiB on one filesystem grow at the same time to exhaustion; then both restart in either order | Both start. At every moment both are promised the same growth in bytes, apart from rounding by less than one chunk. The sum of the promises in bytes never exceeds the budget; no write to an owned chunk fails with `ENOSPC` | `pdisk/ut` | 4 |

### 2.7 Quotas

| ID | Test | Expected result | Where | P |
|---|---|---|---|---|
| QT1 | Hard quota from the formula, database filled | The quota error comes before any PDisk turns YELLOW | Functional | 6 |
| QT2 | Quota set far too high, block colour enabled | Writes to the database are blocked before single writes start to fail at PRE_ORANGE; a database on other PDisks is unaffected | `ut_blobstorage` (`DatabaseSpace`), functional | 6 |
| QT3 | Delete data after QT1 and QT2 | Writes resume at the soft quota or unblock colour | Functional | 6 |
| QT4 | Overall and per-pool-kind quotas | Same behaviour as on block devices | `DataShardDiskQuotas` (`ydb/core/tx/datashard/datashard_ut_disk_quotas.cpp`), `test_database_with_disk_quotas` (`ydb/tests/functional/serverless/test_serverless.py`) | 6 |
| QT5 | Sum of quotas above physical capacity | Warning in the tool and the health check | `THealthCheckTest`, dstool tests | 6 |
| QT6 | 3-node `mirror-3-dc` with a quota for R = 6; one node stays down while all data is overwritten | No PDisk reaches PRE_ORANGE | Functional | 7 |

### 2.8 Recovery and durability

| ID | Test | Expected result | Where | P |
|---|---|---|---|---|
| DR1 | Kill the process at random points under load | `TPDiskFIT` checks pass | `ut_pdiskfit` | 1, 3 |
| DR2 | Simulated power loss after every single filesystem call during creation of a batch, deletion, WIPING, `obliterate` and formatting | Committed chunks intact; no chunk was handed out whose file or directory entry is not durable; unused files removed; interrupted format restarts with the previous metadata still readable; a disk that reads as formatted has all its files; in a shred build, every deleted dirty file was wiped first | T2 | 1, 3 |
| DR3 | Power loss on real ext4 and XFS, for example with `dm-log-writes` or a VM reset. L14 repeats it on real devices for each sync mode | As DR2 | T3, separate job | 7 |
| DR4 | Restart with thousands of chunk files | Startup time reported, including the check and opening of all files, and compared with a file-backed PDisk (Q15) | `pdisk/ut` | 3 |
| DR5 | Damaged `system`, `log` and `metadata` sectors | Same result as on a block device (`TYardTestRestore`) | `pdisk/ut` | 2 |
| DR6 | Lost reservation and shared extents after a reflink copy, in chunk files and in the fixed files | Repaired at startup | T3 | 3 |

### 2.9 Performance tests

**Smoke tests.** Goal: show that a low load works well and that nothing is grossly wrong. Baseline: today's file-backed PDisk on the same filesystem. The limits are starting points, to be fixed after the first runs.

| ID | Test | Limit |
|---|---|---|
| L1 | PDisk log load, one writer (`PDiskLogLoad`). Also report the log records, device writes and flushes per log batch | p99 at most 1.3 × baseline |
| L2 | PDisk chunk write and read (`PDiskWriteLoad`, `PDiskReadLoad`) | Throughput at least 0.8 × baseline |
| L3 | `ydb workload kv`, low rate, 1 hour | p99 at most 1.3 × baseline; no reservation waits longer than 100 ms |
| L4 | Burst of new chunks after idle time | No timeouts; READY pool refills |
| L5 | Idle cluster | No measurable write activity from `TFileSetOps` or BSC metrics |
| L6 | L1 to L3 on a filesystem that is 90 % full and fragmented | Reported, no limit |

**Comparisons and loads that decide open questions.** They run on real SATA and NVMe devices (T7). L7, L8 and L9 run first in phase 0 with a stand-alone program (P0.11) and then in phase 7 with a FileSet. The others run in phase 7.

| ID | Test | Limit or decision |
|---|---|---|
| L7 | `O_SYNC` against `O_DSYNC`: writes of 4 KiB, 64 KiB, 256 KiB and 1 MiB at queue depths 1, 4 and 16, into files that were written before and into files that were only allocated. Record whether the device supports FUA | Q12. `O_DSYNC` becomes the default only if it improves p99 at low load on at least one kind of device, makes it worse on none, and L14 passes |
| L8 | First writes into a new chunk with the three values of `chunk_prepare`: `fallocate` only, zero fill before READY, zero fill when idle. Also L3 with each of them | Q13. Report the latency of the first writes and the extra bytes written per GiB of user data. The default changes only if the gain is worth these writes on a small SSD |
| L9 | Creation in batches of 1, 4, 8 and 16 files, with the syncs one after another and overlapping, while a log writer runs | Q14. Report the time until READY, the waiting time of reservations, and p99 of the log writes |
| L10 | A limit of 16 open files with several hundred chunks in use: random chunk reads and writes together with log writes | p99 of the log writes within the limit of L1. Report the waiting time for an `open` (Q15) |
| L11 | Three PDisks write at the same time on one filesystem; one of them creates chunks | Reported per PDisk and compared with one PDisk |
| L12 | L1 and L2 while the periodic file check and `FIEMAP` run over all files | p99 within the limits of L1 and L2; otherwise the check has to run more slowly |
| L13 | Idle cluster for 1 hour, with 4,096 open files per PDisk | CPU, memory and device writes reported and compared with file-backed PDisks (Q15) |
| L14 | Power cut under load for each sync mode that `sync_mode` allows, also right after chunks were created | No acknowledged write is lost, no committed chunk is damaged. For `O_SYNC` the test is required for v1; without a device of T7, DR3 takes its place. For `O_DSYNC` it is required before that mode can become the default |

**Matrix for L7 to L11:** ext4 and XFS; filesystem filled to about 20 %, 90 % and 98 %; one PDisk and three PDisks. At 98 % the default reserve of 5 % stops growth, so the test lowers `filesystem_reserve` or uses existing chunks. Report p50, p95, p99 and p99.9, CPU time per operation, device writes, flushes, and the waiting time of reservations. For the target deployment, p99 at low load matters more than peak throughput.

If the devices are not available, L7 and L8 stay open, and v1 keeps `O_SYNC` and `fallocate` without zero fill (specification section 16.1).

### 2.10 Regression of the block-device PDisk

| ID | Test | Expected result | P |
|---|---|---|---|
| B1 | All suites in `pdisk/ut`, `pdisk_io/ut`, `ut_blobstorage`, `ut_vdisk*`, `nodewarden/ut`, `bscontroller/ut*` with the default backend | No change except the items of specification section 15.2 | Every phase |
| B2 | `TPDiskFIT` on a file-backed PDisk | No change | 1, 2, 3 |
| B3 | PDisk formatted by the previous release, opened by the new one, and back (`ydb/tests/compatibility`, `PDiskCompatibilityInfo`) | Works both ways | 1, 7 |
| B4 | PDisk load tests before and after | No significant difference | 2, 3 |
| B5 | Sanitizer builds of `pdisk/ut` | Clean | Every phase |
| B6 | Older binary started with a FileSet directory in its configuration | Open error; files unchanged | 7 |

### 2.11 Stability

| ID | Test | Expected result | P |
|---|---|---|---|
| N1 | Long run with existing nemeses on a FileSet cluster | No VDisk stuck in an error state, no lost data | 7 |
| N2 | The same with T6 filling and freeing filesystems at random | As N1; space use returns to its normal level | 7 |

## 3. Requirement coverage

| Requirement | Tests |
|---|---|
| R1 Files on demand | U1, U2, U8, I2, I5, S9, DR2 |
| R2 Separate service areas | U3, U6, U7, U13, U18, I7, I9, I12, I16, I18, I19, S6, DR5 |
| R3 Shared filesystem | U9, U10, U15, I13, M1–M9 |
| R4 Full filesystem | U5, U8, U14, U16, I4, I15, I17, S1–S8 |
| R5 No lost writes | U17, I3, I19, X1, X2, X5–X8, DR1–DR3, S8, L14, N1, N2 |
| R6 Explicit detection | U11, F7, S10, X3, X4, X9, DR4, DR6 |
| R7 Consumers | I1, I6, I14, I15, F4–F6, F8 |
| R8 Block devices unchanged | U4, U13, U18, I18, B1–B6 |
| R9 Quotas | U12, QT1–QT6 |
| R10 Observability | S1, S7, M2, M7, QT5 |
| R11 Security | F2, I8, I10 |
| R12 Configuration | F1–F3, F9 |
| R13 Growth | S9 |
| Read-only mode (specification section 6.6) | U11, I11 |
| Target load (specification section 2.1) | L1–L6, L10–L13 |
| Performance questions Q12 to Q15 | L7–L10, L13, L14, DR4 |

## 4. Running the tests

```bash
# PDisk unit and integration tests
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut 2>&1 | tail
./ya make --build relwithdebinfo -tA ydb/library/pdisk_io/ut 2>&1 | tail

# Only the new suite (working name)
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F 'TPDiskFileSet*' 2>&1 | tail

# Shred build
./ya make --build relwithdebinfo -DYDB_ENABLE_PDISK_SHRED=yes -tA ydb/core/blobstorage/pdisk/ut -F 'ShredPDisk*' 2>&1 | tail

# Crash recovery (large tests, Linux only)
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_pdiskfit/ut 2>&1 | tail

# Functional tests
./ya make --build relwithdebinfo -tA ydb/tests/functional/blobstorage -F 'test_fileset_pdisk.py' 2>&1 | tail

# Repeat race-prone tests
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F 'TPDiskFileSet*' --test-retries 50 2>&1 | tail
```

## 5. Exit criteria for v1

- All v1 tests pass on ext4 and XFS, on every kernel in the supported list.
- No open defect that can lose data, crash the process or block recovery.
- S1 to S4 pass 100 times in a row in the `pdisk/ut` version and 10 times in a row in the functional version.
- N1 and N2 finish without manual intervention.
- Block-device regression shows no functional change except the items of specification section 15.2.
- Every limit marked as a starting point has been confirmed or replaced.
- Each of Q12 to Q15 is answered by its measurement, or its safe default is kept and the question stays open. No default changes without the measurement.
- An engineer who did not work on the feature can deploy a cluster and handle a full filesystem using only the documentation.

---

# Appendix A. Evidence index

Paths are relative to the repository root. `pdisk/` stands for `ydb/core/blobstorage/pdisk/`, and `vdisk/` for `ydb/core/blobstorage/vdisk/`.

## A.1 Facts and sources

| Fact | Source |
|---|---|
| Layout constants, `TDiskFormat`, `Offset`, SysLog sizing, format flags | `pdisk/blobstorage_pdisk_data.h` |
| Disks below 800 GiB use 32 MiB chunks | `pdisk/blobstorage_pdisk_tools.cpp` (`FormatPDisk`), `pdisk/blobstorage_pdisk_actor.cpp` (`TPDiskFormatBigChunkException`) |
| `PhysicalChunkSize`; highest field number 2013 | `ydb/core/protos/blobstorage_pdisk_config.proto` |
| Format, `ftruncate`, obliterate | `pdisk/blobstorage_pdisk_tools.cpp` (`FormatPDisk`, `ObliterateDisk`), `pdisk/blobstorage_pdisk_impl.cpp` (`WriteDiskFormat`) |
| Order of formatting: unfinished mark, metadata, SysLog, final record | `pdisk/blobstorage_pdisk_impl.cpp` (`WriteDiskFormat`) |
| Automatic formatting | `pdisk/blobstorage_pdisk_impl.cpp` (`IsFormatMagicValid`), `pdisk/blobstorage_pdisk_actor.cpp` |
| Reading and repairing the format record | `pdisk/blobstorage_pdisk_impl.cpp` (`ReadChunk0Format`) |
| Key rotation passes only `TDiskFormat`; separate `TPDisk` objects for formatting and re-encryption | `pdisk/blobstorage_pdisk_actor.cpp` (`ReencryptDiskFormat`), `pdisk/blobstorage_pdisk_tools.cpp` (`FormatPDisk`) |
| Format information for the command line | `pdisk/blobstorage_pdisk_tools.cpp` (`ReadPDiskFormatInfo`), `ydb/core/driver_lib/cli_utils/cli_cmds_format_info.cpp` |
| Open flags, `flock`, trim, missing `ENOSPC` case, `TryAgain` without `O_DIRECT` | `ydb/library/pdisk_io/aio_linux.cpp` (`TAsyncIoContextLibaio`) |
| io_uring class maps `ENOSPC`, but is never created | `ydb/library/pdisk_io/aio_linux.cpp` (`TAsyncIoContextLiburing`, `CreateAsyncIoContextReal`) |
| I/O context is private; `Setup()` loop and abort; when requests are destroyed; submit thread | `pdisk/blobstorage_pdisk_blockdevice_async.cpp` (`TRealBlockDevice::Initialize`, `TSharedCallback::Exec`, `FreeOperation`, `TSubmitThread`) |
| `Sync` means `O_SYNC` on Linux; sync helpers that report `EROFS` and `EINVAL` as success | `util/system/file.cpp` (constructor of `TFileHandle`, `Flush`, `FlushData`, `FlushCache`) |
| `FlushAsync` is a read of zero bytes and waits for all earlier operations | `pdisk/blobstorage_pdisk_blockdevice_async.cpp` (`FlushAsync`, `TSharedCallback::Exec`), `pdisk/blobstorage_pdisk_util_flightcontrol.cpp` |
| One submit thread; the PDisk thread waits behind it; operations are numbered when they are submitted | `pdisk/blobstorage_pdisk_blockdevice_async.cpp` (`TSubmitThreadBase::Schedule`, `TSubmitThread::Submit`) |
| Operations are counted per chunk when a request is accepted | `pdisk/blobstorage_pdisk_impl.cpp` (`PreprocessRequest`, `OperationsInProgress`) |
| Directories rejected | `ydb/library/pdisk_io/file_params_linux.cpp` (`DetectFileParameters`) |
| Metadata chunks from the end of the disk; metadata before formatting; direct size lookup | `pdisk/blobstorage_pdisk_impl_metadata.cpp` (`InitFormattedMetadata`, `HandleNextWriteMetadata`) |
| Metadata can get lost while formatting: position and key in the format area, ignored result, no error from `PwriteSync()` | `pdisk/blobstorage_pdisk_data.h` (`TMetadataFormatSector`), `pdisk/blobstorage_pdisk_impl.cpp` (`WriteDiskFormat`), `pdisk/blobstorage_pdisk_impl_metadata.cpp` (`WriteMetadataSync`, `CheckMetadataFormatSector`), `pdisk/blobstorage_pdisk_completion_impl.h` (`TCompletionSignal`) |
| No format with unreadable metadata; metadata access in the error state | `pdisk/blobstorage_pdisk_actor.cpp` (handler of `TEvPDiskMetadataLoaded`, `InitError`) |
| Quorum of distconf and of its static groups | `ydb/core/blobstorage/nodewarden/distconf_quorum.cpp` (`HasConfigQuorum`, `TDiskQuorumLayout::HasQuorum`, `HasStorageQuorum`), `ydb/core/blobstorage/groupinfo/blobstorage_groupinfo.cpp` (`CheckGeometryFailModelForGroupDomains`), `ydb/core/blobstorage/groupinfo/blobstorage_groupinfo_quorum_mirror3dc.cpp` (`CheckMirror3dcFailModelForGroupDomains`) |
| Reading and writing metadata from the command line | `ydb/core/driver_lib/cli_utils/cli_cmds_disk.cpp` (`TClientCommandDiskMetadataRead`, `TClientCommandDiskMetadataWrite`) |
| SysLog requests that cross a chunk boundary | `pdisk/blobstorage_pdisk_syslogreader.cpp` (`TSysLogReader::Start`), `pdisk/blobstorage_pdisk_tools.cpp` (`ReadPDiskFormatInfo`), `pdisk/blobstorage_pdisk_writer.h` (`TBufferedWriter`) |
| Reservation, implicit allocation, release | `pdisk/blobstorage_pdisk_impl.cpp` (`AllocateChunkForOwner`, `ChunkReserve`, `ReturnChunkToFreeList`, `ForceDeleteChunk`, `ReleaseUncommittedChunks`) |
| Deletion after the durable record | `pdisk/blobstorage_pdisk_impl_log.cpp` (`OnLogCommitDone`, `DeleteChunk`) |
| Log allocation and its limits | `pdisk/blobstorage_pdisk_impl_log.cpp` (`InitializeKeeperLogParams`, `AllocateLogChunks`) |
| Startup order and `ChunkQuotaError` | `pdisk/blobstorage_pdisk_impl_log.cpp` (`ProcessReadLogResult`) |
| Log cut threshold | `pdisk/blobstorage_pdisk_impl.cpp` (`AskVDisksToCutLogs`) |
| Log chunk needed by a start; when it is refused | `pdisk/blobstorage_pdisk_impl_log.cpp` (`InitCommonLogger`, `LogNonceJump`, `PreallocateLogChunks`, `AllocateLogChunks`), `pdisk/blobstorage_pdisk_impl.cpp` (`UsableSectorsPerLogChunk`) |
| Recovered log position: first bad sector, or the end of the chunk if the reference to the next one is not valid | `pdisk/blobstorage_pdisk_logreader.cpp` (`TLogReader::Exec`, `UpdateLastGoodToWritePosition`, `ProcessNextChunkReference`) |
| The writer needs the next chunk before it finishes the last usable sector | `pdisk/blobstorage_pdisk_writer.h` (`NextSector`, `SwitchToNewChunk`) |
| Abort in the flush if no log chunk is left | `pdisk/blobstorage_pdisk_impl_log.cpp` (`LogFlush`) |
| Log batches; one write per buffer; buffer sizes | `pdisk/blobstorage_pdisk_impl_log.cpp` (`ProcessLogWriteQueue`, `ProcessLogWriteBatch`), `pdisk/blobstorage_pdisk_writer.cpp` (`TBufferedWriter`), `pdisk/blobstorage_pdisk_config.h` (`BufferPoolBufferSizeBytes`) |
| Checks of an allocation; what the colour and the headroom include | `pdisk/blobstorage_pdisk_impl.cpp` (`AllocateChunkForOwner`), `pdisk/blobstorage_pdisk_chunk_tracker.h` (`EstimateAllocationColor`, `EstimateSpaceColor`, `GetAllocationHeadroom`, `GetStaticReserveFloor`) |
| Pools, colours, runtime resizing, static-group log part, `OwnerSystemReserve` of 5, `ColorBorderOccupancy` | `pdisk/blobstorage_pdisk_chunk_tracker.h` (`Reset`, `RecomputeCommonStaticLog`, `RecomputeStaticReserve`, `SetTotal`), `pdisk/blobstorage_pdisk_quota_record.h` |
| Percentages and minimum chunk counts of the colours | `pdisk/blobstorage_pdisk_color_limits.h` (`MakeChunkLimits`, `MakeLogLimits`) |
| Quota checks require more free chunks than the boundary | `pdisk/blobstorage_pdisk_quota_record.h` (`TryAllocate`, `EstimateSpaceColor`, `GetHeadroomBelow`) |
| Allocation purposes, their rank and reserves | `pdisk/blobstorage_pdisk_allocation.h`, `pdisk/blobstorage_pdisk_chunk_tracker.h` (`SetAllocationReserves`, `GetAllocationReserve`) |
| System reserve: default 0, passed on every call by two callers | `ydb/core/protos/config.proto` (`SystemReserveChunks`), `pdisk/blobstorage_pdisk_impl.cpp` (`AllocateChunkForOwner`, `UpdateCompactionArbiter`) |
| Users of the free-chunk count | `pdisk/blobstorage_pdisk_impl.cpp` (search for `GetFreeChunkCount`), `pdisk/blobstorage_pdisk_mon.cpp` (`UpdateStats`) |
| Compaction arbiter runs in every PDisk cycle | `pdisk/blobstorage_pdisk_impl.cpp` (`Update`, `UpdateCompactionArbiter`, `TCompactionArbiterSpace`) |
| Shred protocol, dirty chunks | `pdisk/blobstorage_pdisk_impl.cpp` (`GetUnshreddedFreeChunk`, `ProgressShredState`) |
| Where dirty marks are set: on release, deletion and log replay, not on reservation or write | `pdisk/blobstorage_pdisk_impl.cpp` (`ChunkForget`, `ReleaseUncommittedChunks`, `KillOwner`), `pdisk/blobstorage_pdisk_impl_log.cpp`, `pdisk/blobstorage_pdisk_logreader.cpp` (`ProcessReadLogRecord`) |
| Reported sizes | `pdisk/blobstorage_pdisk_impl.cpp` (`WhiteboardReport`) |
| Halt detector | `pdisk/blobstorage_pdisk_mon.cpp` (`UpdateDeviceHaltCounters`), `pdisk/blobstorage_pdisk_actor.cpp` |
| Descriptor for DDisk | `pdisk/blobstorage_pdisk_impl.cpp` (`EnsureSharedUringRouter`) |
| Overflow in startup trim | `pdisk/blobstorage_pdisk_impl.cpp` (`TrimAllUntrimmedChunks`) |
| Device type guessed from the path | `pdisk/blobstorage_pdisk_config.h` (`RetrieveDeviceType`) |
| `OUT_OF_SPACE` as a terminal error; abort if the space flag is missing | `vdisk/common/vdisk_context.h` (`CheckPDiskResponse`), `vdisk/common/vdisk_pdisk_error.h` (`TPDiskErrorState::Set`), `vdisk/skeleton/blobstorage_skeletonfront.cpp` (handler of `TEvPDiskErrorStateChange`) |
| Which writes pass at which colour | `vdisk/skeleton/skeleton_oos_logic.cpp` |
| Log colour merged into the VDisk colour | `vdisk/common/vdisk_outofspace.h` |
| Fresh buffer of 64 MiB, tiny-disk settings | `vdisk/common/vdisk_config.cpp`, `vdisk/localrecovery/localrecovery_public.cpp` |
| Replication pauses at YELLOW | `vdisk/repl/blobstorage_hullrepljob.cpp` (`CheckSpace`, `SwitchToRetriableErrorState`) |
| PDisk started from the path alone | `ydb/core/blobstorage/nodewarden/node_warden_pdisk.cpp` (`GetPDiskForMetadata`) |
| Feature flags and the first drives come from the start-up configuration | `ydb/core/config/init/init_impl.h`, `ydb/core/driver_lib/run/kikimr_services_initializers.cpp` (`nodeWardenConfig`), `ydb/core/blobstorage/nodewarden/node_warden_impl.cpp` (`DeriveStorageConfig`), `ydb/core/blobstorage/nodewarden/distconf.cpp` (`PrevDrivesToRead`) |
| Further drives from stored configurations; flags that change at runtime | `ydb/core/blobstorage/nodewarden/distconf_persistent_storage.cpp` (handler of `TEvStorageConfigLoaded`), `ydb/core/cms/console/feature_flags_configurator.cpp` |
| Slot size needs a drive size | `ydb/core/blobstorage/nodewarden/node_warden_pdisk.cpp` (marker `NW115`) |
| `PDiskConfig` mismatch for static PDisks | `ydb/core/mind/bscontroller/config_fit_pdisks.cpp` |
| When BSC stores metrics | `ydb/core/mind/bscontroller/disk_metrics.cpp` (`CompareMetrics`) |
| Group capacity | `ydb/core/mind/bscontroller/bsc.cpp` (`ScaleGroupResource`) |
| Database block colour and its scope | `ydb/core/mind/bscontroller/database_space.h`, `ydb/core/tx/schemeshard/schemeshard__storage_space.cpp` |
| Database quotas | `ydb/public/api/protos/ydb_cms.proto`, `ydb/core/tx/schemeshard/schemeshard_info_types.cpp` (`CheckDiskSpaceQuotas`) |
| Health-check thresholds | `ydb/core/health_check/health_check.cpp` (`FillPDiskStatus`) |
| Good and bad PDisk states | `ydb/core/cms/sentinel.cpp` (`IsGoodState`) |
| User, descriptor limit and restart policy in units | `ydb/deploy/systemd_services/ydbd-storage.service` |
| Overhead of 2; redundancy factor 3, and 6 for long outages | `ydb/docs/en/core/devops/concepts/capacity-planning.md` |
| Minimum disk size | `ydb/docs/en/core/_includes/storage-device-requirements.md` |
| `disk` group in the deployment guide | `ydb/docs/en/core/devops/deployment-options/manual/initial-deployment/deployment-preparation.md` |
| `disk_scope` | `ydb/docs/en/core/reference/configuration/host_configs.md` |

## A.2 Callers of chunk reservation

All places outside tests and load generators that reserve chunks, with the default colour bound BLACK unless noted **[code]**.

| Caller | Purpose | Reaction to `OUT_OF_SPACE` |
|---|---|---|
| Compaction: `vdisk/hullop/blobstorage_hullcompact.h` | Maintenance | Gives up this compaction; it is planned again later |
| Fresh data: `vdisk/skeleton/skeleton_fresh_admission.cpp` | That of the write; bound PRE_ORANGE for ordinary writes | Refuses the write |
| Huge blobs: `vdisk/huge/blobstorage_hullhuge.cpp` | That of the write | Refuses the writes that wait for the chunk |
| Sync log: `vdisk/synclog/blobstorage_synclogkeeper_committer.cpp` (implicit allocation) | System | Drops its part on disk; peers fall back to full synchronization |
| Tail of a full synchronization: `vdisk/syncer/syncer_tail_spool.cpp` | Recovery, bound PRE_ORANGE | Ends this attempt |
| **Replication**, index files: `vdisk/repl/blobstorage_hullreplwritesst.h`, `vdisk/repl/blobstorage_hullrepljob.cpp` | Recovery | **VDisk error state** |
| **Full synchronization**, index files: `vdisk/syncer/index_sst_writer.h`, `vdisk/syncer/syncer_merger.cpp` | Recovery | **VDisk error state** |
| **Chunk keeper**: `vdisk/chunk_keeper/chunk_keeper_actor.cpp` | System | **VDisk error state** |
| DDisk: `ydb/core/blobstorage/ddisk/ddisk_actor_chunks.cpp` | Recovery | Shuts itself down. DDisk is not supported on FileSet in v1 |
| Incremental huge-blob keeper: `ydb/core/blobstorage/incrhuge/incrhuge_keeper_alloc.cpp` | Recovery | Asks again at once, without a pause. Not part of P0.8, see below |

**The incremental huge-blob keeper is out of scope for P0.8.** NodeWarden starts a keeper when somebody sends `TEvIncrHugeInit` (`HandleIncrHugeInit` in `ydb/core/blobstorage/nodewarden/node_warden_resource.cpp`). In this commit only the keeper's own unit tests do so, and no VDisk code refers to it. If it is ever used on a FileSet, its retry needs a pause as well.

# Appendix B. Experiments

Environment: a virtual machine with Linux 6.12, coreutils 9.4, ext4 and XFS on 1 GiB loopback images. The machine has no SATA or NVMe device; neither its virtual disks nor the loop devices report FUA support (`queue/fua` is 0). `ydbd` was the official release 25.2.1.26, one node, erasure `none`, a 64 GiB sparse PDisk file.

B.1 to B.12 were made for revisions 1 to 3. For revision 4, the model in B.11 was extended and run again, and B.13 to B.16 are new. No experiment here gives latencies. The programs behind B.8, B.9, B.11, B.13 and B.14 are not part of the repository; the text describes the rules that they implement.

**B.1 Footprint and return of space.** `ydb workload kv`, chunk counts from PDisk counters. Results are in section 3.8 of the specification. Physical chunk size was 34 MiB. After the table was dropped and its chunks were freed, the PDisk file still had 4,202,496 KiB allocated, compared with 4,200,236 KiB before.

**B.2 Full filesystem under a sparse PDisk file.** The PDisk file was placed on the 1 GiB ext4 image and loaded with `ydb workload kv`. When the filesystem was full, `ydbd` aborted with exit code 134:

```
VERIFY failed (2026-12-23T16:42:52.480046Z): PDiskId# 1 path# "/tmp/fsexp/mnt/pdisk.data" IoLibrary# libaio unexpected error in ioEvents[].res, error# 28 strerror# No space left on device
  ydb/library/pdisk_io/aio_linux.cpp:235
  RetErrnoToContextError(): requirement false failed
```

Two restarts on the full filesystem ended the same way.

**B.3 Cost of synchronous 4 KiB writes.** 4,096 sequential direct writes into one 32 MiB file, counted at the loop device:

| Filesystem | File state | Device writes | KiB written | Flushes |
|---|---|---|---|---|
| ext4 | Allocated, never written | 3.0 | 16.0 | 2.0 |
| ext4 | Already written | 2.0 | 4.1 | 1.0 |
| XFS | Allocated, never written | 2.0 | 5.5 | 2.0 |
| XFS | Already written | 2.0 | 4.0 | 1.0 |

Values are per write, with `O_SYNC`. `O_DSYNC` gave the same counts within 0.1. These are counts, not latencies. The loop devices have no FUA, so the case in which the two modes should differ could not occur (section 5.8).

**B.4 Space reservation.**

| Test | ext4 | XFS |
|---|---|---|
| 8 MiB libaio write into a hole when less than 8 MiB is left | `ENOSPC` | `ENOSPC` |
| 1,024 writes of 64 KiB into a fully allocated file on a full filesystem (0 and 0.1 MiB available) | All succeed | All succeed |
| File size after `fallocate(64 MiB)` failed with 20 MiB free | 20 MiB allocated | Empty |
| Space after deleting a file that is still open | Not returned until closed | Not returned until closed |
| Space after closing it | Returned | Returned; for a larger file only after a delay |

**B.5 Copying a chunk file.** The source was a 32 MiB file, fully allocated and partly written. On ext4 all methods produced a fully allocated copy. On XFS, plain `cp -a` made a reflink copy with only the written part allocated. `cp --sparse=never --reflink=never` and `tar` kept full allocation. `FS_IOC_FIEMAP`, called by an ordinary user, showed the missing part as a range without extents, and the written part as shared, in the copy **and in the source**. On the copy, `fallocate` restored the size, and `FALLOC_FL_UNSHARE_RANGE` removed the sharing. ext4 answered `EOPNOTSUPP` to the latter. In a second test, a fully written 32 MiB file was copied with `cp -a`, and the XFS filesystem was filled. All 8,192 direct 4 KiB writes into the original failed with `ENOSPC`. After the copy was deleted, all of them succeeded.

**B.6 `statvfs` on quotas, inodes and reserved blocks.**

| Situation | Result |
|---|---|
| XFS, three directories on one filesystem: block quota of 100 MiB on the first, inode quota on the second, none on the third | First: 100 MiB available. Second: 4 inodes available, and file creation failed with `ENOSPC` after 4 files. Third: the whole filesystem, 909 MiB |
| XFS, block quota of 500 MiB, then another program left only 59 MiB on the filesystem | 59 MiB available on the directory with the quota as well |
| `fallocate` beyond a directory quota | `ENOSPC` |
| ext4 without free inodes | File creation failed with `ENOSPC` while 921 MiB were available |
| ext4, empty 1 GiB image | `f_bfree` 989 MiB, `f_bavail` 921 MiB |

ext4 project quotas could not be tested, because mounting with them failed on this kernel.

**B.7 Creating and deleting files.** Creating, allocating and syncing one 8 MiB file cost 1 to 2 device writes and 2 flushes. Deleting 64 files with one directory sync cost 1 to 2 device writes in total. A directory `fsync` right after the `fsync` of a new file caused no further writes on either filesystem. Batches of new files are in B.15.

**B.8 Quota tracker at start.** A stand-alone program with the original `TChunkTracker`, `TQuotaRecord` and `TColorLimits` headers of this commit and small stubs for the rest. `Reset()` was called as in `ProcessReadLogResult`, with normal and then with extended log limits. Largest number of used log chunks, with a separate log and a static owner:

| Log pool (common + static part) | A running PDisk can use | `Reset()` accepts |
|---|---|---|
| Block device with default limits, 200 + 70 | 241 | 189 |
| 14 + 2 | 13 | 13 |
| 21 + 2 | 19 | 19 |
| 39 + 5 | 39 | 37 |

- Beyond the last column, `Reset()` fails with "Error InitialAllocate with SeparateCommonLog", which the PDisk reports as `ChunkQuotaError`.
- `ProcessReadLogResult` tries `Reset()` with normal log limits first, and then with extended ones on the same object. With the default limits, the second attempt was needed from 180 log chunks on. It then showed twice the used chunks in the shared pool: 2,000 instead of 1,000. With 3,895 or more of 7,789 pool chunks in use, it failed.
- A static owner added after `Reset()` got no static log part.
- Pools with a static part of 3 chunks, and what remains for a restart, are in B.13.
- With `S + L + M + used + READY` chunks in total and the `OwnerSystemReserve` record of 5, `Reset()` failed with 0 and 3 READY chunks and worked with 4. With a pool of exactly used + READY, it worked for every number of READY chunks from 0 to 20, as long as no second attempt was needed.

**B.9 Pool shrinks because other software fills the filesystem.** The same program with the checks of `AllocateChunkForOwner` and a prototype of the resizing in section 8.2. 366 chunks shrink to 10 in use + 22 READY. READY chunks taken in this order, one at a time:

| Request | Today's limits | Fixed floors and system reserve of 3 |
|---|---|---|
| Ordinary user writes | 16, leaving 6 | 9, leaving 13 |
| User writes that must be accepted (bound RED) | 2, leaving 4 | 5, leaving 8 |
| Recovery | 1, leaving 3 | 0, leaving 8 |
| Compaction | 0 | 5, leaving 3 |

With 100 and 300 chunks in use, with 16 READY chunks, and with a pool of 174 chunks, the second column always ended at 8 before compaction.

The same sequence with different system reserves, for 60 chunks in use and 22 READY, always with the fixed floors. Chunks left after each kind of request:

| System reserve | Ordinary user writes | User writes that must be accepted | Recovery | Compaction | Sync log |
|---|---|---|---|---|---|
| 0, the default of the control | 13 | 5 | 3 | 3 | 3 |
| 3 | 13 | 8 | 8 | 3 | 3 |
| 10 | 15 | 15 | 15 | 3 | 3 |

With 3 chunks left, the colour was RED.

Shrinking the tracker from 366 to 116 and growing it back restored all limits, the static reserve and the colour-border occupancy.

**B.10 No `O_DIRECT`.** `ydbd admin blobstorage disk info` on a file on ramfs used 100 % of a CPU until it was killed. On ext4 the same command returned in 0.15 s. tmpfs on this kernel supports `O_DIRECT`.

**B.11 Model of the broker and the reservation queue.** A Python program of about 150 lines that implements sections 6.2, 6.3, 6.4, 8.1 and 8.2 with random durations of the creation batches. For revision 4 it was extended by the check of section 8.2 after a shrink, budgets in bytes and files, different chunk sizes and creation in batches, and all scenarios were run again. Eight fixed scenarios (three equal PDisks; one busy PDisk; other software fills and frees the filesystem; a directory quota; no inodes; an oscillating neighbour; `physical_limit`; chunks of 16, 32 and 64 MiB on one filesystem) and 300 random ones with 1 to 8 VDisks per PDisk and mixed chunk sizes. In every step it checked that:

- the promised growth never exceeds the budget in bytes or in files, and the pool is never below used + READY + creating;
- no grant leaves fewer READY files than its class must leave;
- after the pool has shrunk, every request that still waits passes the admission check behind the ones ahead of it;
- each request gets at most one answer, and none is left waiting longer than the limit.

Comparison with the rule of revision 3, which checked only the table of section 6.2 after a shrink:

- *State of remark R1:* pool of 768 chunks, 491 in use, 13 READY, one user write for 1 chunk waits, pool shrinks to 510. The old rule grants the request and leaves 18 free chunks, below PRE_ORANGE at 25. The new rule refuses it.
- *The 300 random scenarios:* the old rule granted 34 requests that would not have been admitted any more after a shrink, the new one none. In return, 182 instead of 146 requests were refused after a shrink, of about 168,700 grants.

The definition of `pending_i` matters. If files count as pending until their batch ends, instead of until their `fallocate` has returned, the pool in the quota scenario changed 20 times instead of never.

The model is a check of the rules, not of any YDB code. It ignores personal quotas, the static-group reserve, and everything a VDisk does. B.14 covers the first two with the original tracker.

**B.12 Overwriting a file before it is deleted.** A fully written 32 MiB file was overwritten twice and then deleted, on 512 MiB images. Data written to the loop device, the same in two runs on ext4 and XFS:

| Method | Before `unlink` | In total, after a final `sync` |
|---|---|---|
| Two buffered passes | 0 MiB | 0 MiB |
| Two buffered passes, one `fsync` | 32 MiB, one pass | 32 MiB |
| Two passes with `O_DIRECT` and `O_SYNC` | 64 MiB, both passes | 64 MiB |

`O_DSYNC` was not tested here.

**B.13 Log pool: highest occupancy and restarts.** The first program uses only the original tracker headers. It takes log chunks with the checks of `AllocateLogChunks()` until each kind of log write is refused. Highest number of used chunks, without the chunk for a flush:

| Log pool (common + static part) | Ordinary, dynamic VDisk | Ordinary, static VDisk | May be written in RED, dynamic VDisk | May be written in RED, static VDisk |
|---|---|---|---|---|
| 14 + 2 (revision 3) | 11 | 11 | 12 | 13 |
| 14 + 3 | 11 | 13 | 12 | 14 |
| 15 + 3 | 12 | 14 | 13 | 15 |
| 21 + 3 | 17 | 19 | 18 | 20 |
| 39 + 5 | 33 | 38 | 35 | 39 |

With a static part of 2, an ordinary write of a static VDisk gets no further than one of a dynamic VDisk. In every pool of 8 to 64 chunks, at least 2 chunks remain that no log write can take.

The second program is a model of the log at the level of sectors, on top of the same headers. It repeats the arithmetic of `PreallocateLogChunks()`, `LogHeader()`, `LogDataPart()`, `TerminateLog()`, `NextSector()`, `LogFlush()`, `InitCommonLogger()` and `LogNonceJump()`. A crash keeps any prefix of the sectors written since the last flush.

- **Chunks needed by one start,** for every recovered position in a chunk with 8,189 usable sectors, numbered from 0: none up to sector 8,187; one in sector 8,188, for the nonce jump; one at the end of the chunk, for the switch. Never two.
- **Full log with today's rules.** One VDisk writes records that may be written in RED, nobody cuts the log, and every record is followed by a flush; 200 runs per case. Most runs ended with a refused record. `LogFlush()` found no chunk, which aborts the process, in 25 runs with a block-device pool of 200 + 70 and a static VDisk, in 20 with a pool of 200 and no static VDisk, and in 5 and 24 with 14 + 2 and a dynamic or static VDisk. With the margin of one eighth of a chunk it never happened.
- **Random records, cuts and crashes,** 2,000 runs per pool with about 200,000 restarts, and small chunks of 64 sectors to reach the limits often. With the rules of revision 3 and 14 + 2 chunks, 670 runs ended in the abort and 164 in a start without a log chunk. With the rules of section 7.1, no run of any pool ended in the abort. No start took more than one chunk. A reserve chunk was taken only after at least 8 restarts in the same chunk, which is the margin at this chunk size. No restart changed the log colours. With 14 + 3 chunks, a start failed only after at least 26 more restarts since the first reserve chunk had been taken.
- **Restarts in a row from the highest occupancy,** 14 + 3 chunks of 32 MiB. With restarts only, restart 1,032 takes the first reserve chunk, and restart 25,599 is the first that fails. If the VDisks write after every restart until they are refused, and never cut the log, restart 4,114 is the first that fails.

This is a check of the rules and of the arithmetic, not a test on a PDisk.

**B.14 Checking waiting reservations again after a shrink.** The original tracker headers, the checks of `AllocateChunkForOwner()` and the sequence of section 8.2. In each case one request for 1 chunk was admitted and waits, and then the pool shrinks:

| Waiting request | Pool | In use | What refuses it | Table of section 6.2 alone |
|---|---|---|---|---|
| Ordinary user write | 768 → 510 | 491 | Colour of the pool: PRE_ORANGE starts at 25 | Keeps it |
| User write that must be accepted (bound RED) | 768 → 500 | 491 | Headroom | Keeps it |
| Ordinary user write, colour border ORANGE | 900 → 720 | 280, of these 240 by its owner | Personal quota | Keeps it |
| Ordinary user write, next to a static VDisk without chunks | 1,200 → 745 | 700 | Static reserve | Keeps it |
| Recovery | 768 → 499 | 491 | Headroom | Refuses it |
| Compaction | 768 → 494 | 491 | BLACK | Refuses it |

In 194,000 random cases with 1 to 8 waiting requests of three VDisks, the free count was never negative after the change. Limits, use, static reserve, colours and headroom of all VDisks were always the same as in a new tracker with the new limit, the same chunks and the requests that were kept. The table alone would have kept 753,532 requests instead of 720,938.

If the check also ran when the pool stays the same or grows, it would refuse a few waiting requests, 131 in 49,732 cases. The reason in most of them: a request of a better class arrived later and is now counted first.

**B.15 Creating chunk files in batches.** Files of 32 MiB were created, allocated and synced, and then the directory was synced once. Mean of 20 repetitions, counted at the loop device. Flushes per batch:

| Files in the batch | Each file synced before the next is created, ext4 / XFS | All created first, then synced one after another, ext4 / XFS | The same with overlapping syncs, ext4 / XFS |
|---|---|---|---|
| 1 | 2.0 / 2.0 | 2.0 / 2.0 | 2.0 / 2.0 |
| 4 | 8.1 / 8.0 | 5.0 / 5.0 | 2.0 / 4.0 |
| 8 | 16.1 / 16.0 | 9.0 / 9.0 | 3.4 / 5.7 |
| 16 | 32.0 / 32.0 | 17.0 / 17.0 | 6.8 / 8.1 |

- On ext4, 8 files also wrote 44 KiB instead of 256 KiB.
- Syncing the directory after every file instead of once changed nothing.
- With `O_SYNC` on the descriptor that creates and allocates the files, every variant needed about 3 flushes per file, whatever the size of the batch.
- `statvfs` right after `fallocate`, before any sync, already showed the full 32 MiB as used, for 20 of 20 files on both filesystems.

These are counts on a loop device. They say nothing about latency or about the effect on other I/O.

**B.16 Lock on a directory.** On ext4 and XFS, one process took an exclusive `flock` on a directory. A second process was refused, also through a symbolic link to the directory and after files inside had been created and renamed. After the first process closed the descriptor, the second one got the lock.

# Appendix C. Sizing arithmetic

**SysLog.** Record size = 3,128 bytes (`TSysLogRecord`) + 2,048 bytes (first nonces) + 10 bytes per chunk + 1 bit per chunk. A sector carries 4,064 bytes minus page headers. SysLog = 16 × sectors per record × 3 × 4 KiB.

**Log pool.** Smallest pool whose colour is still GREEN when `cut threshold + 1` chunks are used, plus the static-group part. For 16 VDisks: the threshold is 20, so 21 chunks may be used. Of 44 chunks, 5 are the static part. CYAN starts at 17 free chunks of the other 39, and 18 are free. Used chunks at which each colour first appears, for the common part alone:

| Common part | CYAN | LIGHT_YELLOW | YELLOW | PRE_ORANGE | RED | BLACK |
|---|---|---|---|---|---|---|
| 8 | 1 | 2 | 3 | 5 | 7 | 8 |
| 14 | 6 | 7 | 8 | 10 | 12 | 13 |
| 15 | 7 | 8 | 9 | 11 | 13 | 14 |
| 21 | 12 | 13 | 14 | 16 | 18 | 19 |
| 39 | 22 | 24 | 26 | 31 | 34 | 36 |

Log writes stop one chunk before BLACK. The chunks from there on, in both parts, are the restart reserve of section 7.1.

**User pool.** Free chunks at which each colour starts, with the 13 % base and the fixed minimum counts of section 6.2 (calculated by the original `TQuotaRecord`):

| Pool, chunks | Size at 32 MiB | YELLOW | PRE_ORANGE | RED | Usable before YELLOW |
|---|---|---|---|---|---|
| 64 | 2 GiB | 16 | 12 | 4 | 75 % |
| 128 | 4 GiB | 16 | 12 | 4 | 88 % |
| 256 | 8 GiB | 20 | 12 | 4 | 92 % |
| 512 | 16 GiB | 40 | 25 | 5 | 92 % |

**Minimum for the first start.** With 64 chunks, YELLOW starts at 16 free chunks. After the floors of one static and one database VDisk (24 chunks), 24 chunks or 768 MiB remain. With fewer chunks, the fixed minimum counts would take most of the pool.

**Worked example**, first row of section 10.3 in the specification: 40 GiB − 2 GiB other software − 2 GiB reserve − 3 × 580 MiB fixed files = 34.3 GiB, or 365 chunks per PDisk. YELLOW starts at 29 free chunks, which leaves 336. Minus a floor of 24 chunks leaves 312 chunks, or 9.8 GiB. Nine PDisks hold 87.8 GiB; divided by 3 copies and by an overhead of 2.5, this gives 11.7 GiB. With R = 6 it is 5.8 GiB.

# Appendix D. Changes after the reviews

Sections D.1 to D.5 describe revision 2, which answers the first review (`pdisk-filesystem-variant-review.md`). Section D.6 describes revision 3, which answers the second one (`pdisk-filesystem-variant-review-2.md`). Every claim was checked in the code before the text was changed.

This appendix is history. Revision 4 changed two of its decisions again: chunk files are no longer opened on the submit thread (D.4, item 6), and waiting reservations are checked after the limits have changed, not before (D.6, item 5). See Appendix E.

## D.1 Blocking issues

| Issue | Result | Specification | Plan | Tests |
|---|---|---|---|---|
| B1 Control path | Fixed. `TRealBlockDevice` is no longer called unchanged | 4, 5.4, 5.5, 12.2, 15.2 | P0.1, P1.1, P1.3, P1.7, P3.2 | U1, U2, U5, X4, X5, X8 |
| B2 Quota accounting | Fixed | 7.1 to 7.4, 8.2 | P0.7, P2.2, P2.4, P4.2, P4.5 | U7, U9, U13, I13, I16, S4 |
| B3 Emergency reserve, waiting reservations | Fixed | 6.2, 6.4 | P3.3, P4.3 | U14, I3, S1, S2 |
| B4 Space broker | Fixed | 8.1, 8.2, 11.2 | P4.1, P4.2 | U10, U15, S7, M7, M8 |
| B5 Obliterate, first format, flag | Fixed | 11.3, 11.4 | P1.2, P1.3, P1.5, P5.1 | I7, F3, F9, DR2 |
| B6 Shred | Fixed | 6.7, 14 | P3.7 | I8 |
| B7 Chunk boundaries | Fixed, and extended to SysLog writes | 3.3, 5.4 | P1.1 | U1, I12 |

## D.2 Review claims that did not fully hold

The conclusions of the review stand in all three cases. Only the reasoning differs, and with it a detail of the solution.

- **B1, end of a request.** The review says that requests are destroyed only together with the device, so nothing marks the end of a request. That is true only after a failure or during a stop, when `FreeOperation` collects them. On normal completion, `TSharedCallback::Exec` calls `DestroyAsyncIoOperation()` right away (`pdisk/blobstorage_pdisk_blockdevice_async.cpp`, line 592). References can be released there, and `OnAsyncIoOperationCompletion()` is not needed.
- **B2, compaction arbiter.** The review asks that resizing calls `UpdateCompactionArbiter()`. `TPDisk::Update()` already calls it in every cycle (`pdisk/blobstorage_pdisk_impl.cpp`, line 5013), and an idle thread waits at most 10 ms (line 5154). It is enough to resize just before that call.
- **B5, feature flag with configuration V2.** The review says that the flag is stored in the metadata that it is needed to read. This holds only in part. At the first start, the directory path and the flags come from the same start-up configuration. Later, distconf can find further directories in stored configurations, while the start-up configuration still has the old flags (sources in A.1). Revision 2 said that a node which knows a directory always knows the flag. That was too strong, as the second review showed, and is corrected in sections 3.6 and 11.3. The solution does not depend on it: the flag guards only formatting.

## D.3 Found while checking the review

- Revision 1 said that replication handles a refused reservation. That was wrong. Replication, full synchronization and the chunk keeper end in the VDisk error state (sections 3.5 and A.2, P0.8, I15).
- A PDisk with a separate log pool can fail to restart when its log is nearly full, or restart with a wrong free-space count. This concerns block devices today (section 3.4, B.8, P0.7, U13).
- An `OUT_OF_SPACE` answer without its status flag aborts the VDisk's process (section 6.4).
- A reflink copy on XFS also harms the original: on a full filesystem, writes into it fail (sections 15.4 and B.5, X9).
- The root of an ext4 filesystem contains `lost+found`, which the directory checks must ignore (section 5.1).

## D.4 Design decisions that changed

The core stays: decisions D1 to D7 and D9 are the same. Changed:

1. **Emergency reserve (D8):** a fixed 12 chunks with limits per kind of request, instead of a value that shrank with the pool.
2. **Static part of the log:** always set aside, instead of only when static VDisks are present.
3. **Lost reservation that cannot be repaired:** the PDisk does not start. Revision 1 started with a warning.
4. **Feature flag:** guards only formatting. Revision 1 also guarded opening.
5. **Shred:** today's protocol, plus overwriting before a dirty file is deleted. Revision 1 overwrote every chunk before deletion.
6. **Shared code (D10):** a small new control interface, and chunk files opened on the submit thread. Revision 1 promised no change in the block device.
7. **VDisk:** needs one fix (P0.8). Revision 1 planned no VDisk change.

## D.5 Important and minor issues

| Review issue | Change |
|---|---|
| Important 1: startup check of the fixed files, shared blocks, start with a lost reservation, read-only mode | Sections 6.6 and 12.3; U11, I11, S10, X9, DR6 |
| Important 2: quotas for small production clusters | Long outages and the ext4 root reserve (10.2, 10.3), slot size (11.2), scope of the block colour (3.7, 10.1); QT6 |
| Important 3: layout record and key rotation | Section 5.3, P1.2; U3, I10 |
| Important 4: chunk locks and sensors | Sections 6.8, 7.4 and 8.3, P2.4, P3.4; I14 |
| Important 5: gaps in the plan and the tests | Dependency of S1 to S4 (Part 2, section 1), filesystems without `O_DIRECT` (P0.1), I10 to I13, meaning of "100 times" (Part 3, section 5) |
| Minor 1: log pool for 16 VDisks | 44 chunks (section 7.1, Appendix C) |
| Minor 2: paths of tests and tools | F8, QT4, P1.5 |
| Minor 3: io_uring class | Section 3.2, P0.1 |
| Minor 4: 34 and 32 MiB chunks | Section 3.8 |
| Minor 5: name of the user | Section 5.1 |
| Minor 6: minimum of 64 chunks | Appendix C |

## D.6 Revision 3: second review

The second review found no blocking issues and left five clarifications. All five hold in the code and were applied. None was rejected.

| Item | Change | Where |
|---|---|---|
| 1. System reserve | FileSet passes a system reserve of at least 3 at both call sites of `SetAllocationReserves()`. The default of the control would turn the reserve off | 6.2, P4.3, I17, B.9 |
| 2. Off by one at BLACK | System, compaction and sync log leave 3 chunks, not 2 | 6.2, 6.4, 8.4, I4, B.11 |
| 3. Shred | Both passes are written directly and synchronously and are on disk before the file is deleted. After a restart, leftover files of free chunks are wiped before they are deleted | 6.6, 6.7, P3.7, U11, I8, DR2, B.12 |
| 4. Space broker | Fallback if `statvfs` fails on the mount point. The formula is written with differences that never go below zero; its results are the same | 8.1, P4.1, U10 |
| 5. Order of a resize; `incrhuge` | Waiting reservations are checked against the new pool before any limit changes. The incremental huge-blob keeper is out of scope for P0.8 | 6.4, 8.2, P0.8, P4.2, U9, A.2 |

Changes that follow from these items or from checking them:

- **Item 2 also applies to ordinary user writes.** They leave 13 chunks, not 12, as Appendix B.9 already showed. The emergency reserve is still 12 chunks: user writes stop before they reach it. Corrected in 6.2, 8.4, phase 4 and S1. With 3 chunks left the colour is RED, not BLACK (8.4, phase 2).
- **Item 3:** the review also allows an `fsync` before `unlink` instead of synchronous writes. The document does not: with two buffered passes and one `fsync`, only one pass reached the disk (B.12).
- **Item 3, found while checking:** in shred builds, a chunk that was reserved and written, but not committed before a crash, can be free without a dirty mark after a restart. FileSet therefore treats every free chunk with a file as dirty after a restart. Block devices keep today's behaviour. This was found by reading the code and not reproduced.
- **Item 1:** the document used "system reserve" for two different things. Sections 7.2, 15.2, B.8 and P2.2 now name the quota record `OwnerSystemReserve`, whose size is 0. The system reserve of at least 3 is the one in section 6.2.
- **Item 4:** `used_i`, `ready_i`, `creating_i`, `absent_i` and `fixed_i` are now defined in section 8.1.
- **B5:** the second review accepted the note in D.2 only in part. It is right, and the note is corrected.

# Appendix E. Revision 4: remarks R1 to R10

This appendix answers the additional review (`fileset-pdisk-review-remarks.md`). **In this appendix, R1 to R10 are the remarks of that review, not the requirements of section 2.2.** Every code claim was checked in the commit named at the top before the text was changed. No remark was rejected.

## E.1 Decisions

| Remark | Result | Decision | Specification | Plan | Tests |
|---|---|---|---|---|---|
| **R1** Waiting reservation after a shrink | Accepted | When the pool shrinks, the charges of the waiting reservations are released, the limits change, and each reservation runs through the same admission check again, in service order. What fails is refused | 6.4, 8.2 | P3.3, P4.2 | U9, U14, U16; B.11, B.14 |
| **R2** Restart with a full log | Accepted | The chunks that no log write can take, because the log would become BLACK, are the reserve: 3 of 17, never less than 2. One start needs at most one. Log writes use at most 14 of 17 chunks and leave a margin in the last one. This also closes an abort in `LogFlush()` | 3.4, 7.1 to 7.3, 8.4, 12.1, 12.2, 15.2 | P0.7, P0.9, P2.2 | U7, U13, U18, I16, I18; B.13 |
| **R3** Metadata while formatting | Accepted | The old copy stays in its own file, `unformatted`, until the new copy and the final format record are durable. The metadata must fit before anything is changed. A failed write is a failed format. For `obliterate` and lost filesystems, a minimum number of other copies and a procedure are defined | 3.2, 5.1, 5.4, 5.5, 11.4, 12.1, 12.2, 15.2 | P0.10, P1.2, P1.3, P1.5 | I7, I19, DR2, F3, F8 |
| **R4** Sync helpers hide errors | Accepted | `IFilesystemOps` returns every `errno`. The helpers of `util` are not used. A chunk becomes READY only after both syncs returned 0 | 6.3, 12.2 | P0.2, P3.2 | U5, U8, U17, DR2 |
| **R5** One chunk size per filesystem | Accepted, second option | The broker shares bytes, and each PDisk converts its share with its own chunk size. A mismatch is no error | 8.1, 11.2 | P4.1 | U10, M9; B.11 |
| **R6** `O_DSYNC` | Accepted | `O_SYNC` stays the default for every write. `O_DSYNC` is a candidate for allocated files, never for formatting, and for shred only after its own proof. Open as Q12. `FlushAsync` is described as an ordering barrier only | 3.2, 5.4, 5.8, 6.7, 11.2, 16.1, 18 | P0.11, P1.1, P7.2 | L7, L14 |
| **R7** First write into a new chunk | Accepted | `fallocate` only stays the default. Three strategies are compared before the defaults are frozen. Open as Q13 | 6.3, 11.2, 16.1, 18 | P0.11, P3.2, P7.2 | L8 |
| **R8** Creation in batches | Accepted with a different design | At most 8 files per batch and one directory sync. All files are created before the first sync, which halves the flushes without any parallel work. Overlapping syncs are a setting, off by default. Open as Q14 | 6.3, 11.2, 16.1, 18 | P0.11, P3.2, P7.2 | U8, DR2, L9; B.15 |
| **R9** Opening files in `Submit()` | Accepted | READY chunks are open before they are handed out. `TFileSetOps` opens closed files, and the request waits before it enters the device queue. The limit is 4,096 files per PDisk, open as Q15 | 5.5, 5.6, 12.2, 16.1, 18 | P1.1, P1.7, P3.2 | U2, U5, X5, L10 |
| **R10** Group commit, io_uring | Accepted | Later work. v1 keeps today's log batches and measures them on FileSet | 5.8, 16.1 | P7.2; part 2, section 4 | L1 |

L11, L12 and L13 were added as the review asked. They belong to no single remark.

## E.2 Code claims that did not fully hold

The conclusions of the review stand in all cases. These details differ:

- **R1, formula.** The review says that PRE_ORANGE is `max(cyan * 50 / 1000, 12)`. The 50 per mille apply to the size of the pool: `max(pool * 50 / 1000, 12)`. The base value `cyan` only determines the per mille (`MakeChunkLimits`, `TDiskColor::CalculateQuota` in `pdisk/blobstorage_pdisk_color_limits.h`). The numbers in the review are right: 510 × 50 / 1000 gives 25.
- **R1, wording of the tests.** A shrink never raises a colour boundary. In the example it falls from 38 to 25, but the free count falls from 277 to 19. U9, U14 and U16 are worded accordingly.
- **R2, a further chunk for the nonce jump.** Each of the two steps can need a chunk, but never both in one start. After the switch, the log is at the beginning of an empty chunk with 8,189 free sectors, and the record needs one (`InitCommonLogger`, `LogNonceJump`, `PreallocateLogChunks` in `pdisk/blobstorage_pdisk_impl_log.cpp`). So one chunk per start covers both steps.

Two gaps are larger than the review says:

- **R3.** `WriteMetadataSync()` returns `false` only if slots are missing. If the write itself fails, it returns `true`, because `PwriteSync()` reports no error.
- **R9.** A blocked submit thread also stops the PDisk thread, as soon as more than 32 KiB are queued (`TSubmitThreadBase::Schedule` in `pdisk/blobstorage_pdisk_blockdevice_async.cpp`).

## E.3 Found while checking the review

- **`LogFlush()` can abort the process when the log pool is full.** This concerns block devices today. It is fixed together with the restart, because the restart alone would not make a full log safe (P0.9, U18).
- **A static log part of 2 chunks is useless for ordinary log writes.** It now has at least 3. The default pool grows from 16 to 17 chunks and the fixed footprint from 548 to 580 MiB per PDisk. Sections 5.7, 7.1, 10.3 and Appendix C are recalculated.
- **Creating files with `O_SYNC` makes every `fallocate` synchronous,** and batches then save nothing. New files are created through a separate descriptor (6.3, B.15).
- **Waiting reservations must not be checked again when the pool grows.** That would refuse requests for no reason (8.2, B.14).
- **Files being created were counted twice** if a sample was taken in the middle of a batch. `pending_i` is now defined exactly (8.1, B.11).
- **The loop devices of B.3 have no FUA,** so that experiment could not show the case in which `O_DSYNC` should be faster (5.8).

Decisions D1 to D10 are the same. D11 and D12 are new.

## E.4 What is known, and how

| Remark | Read in the code | Measured for earlier revisions | Measured or modelled for revision 4 | Still unmeasured |
|---|---|---|---|---|
| R1 | Checks of an allocation | Resizing the tracker (B.9) | B.11, B.14 | Behaviour of a running PDisk |
| R2 | Log writer, reader and start | Limits of `Reset()` (B.8) | B.13 | Both failures on a running PDisk; log use under real load (Q1) |
| R3 | Formatting, metadata, quorum of distconf | | Lock on a directory (B.16) | Size of real distconf records (Q9) |
| R4 | Sync helpers | | | |
| R5 | | `statvfs` (B.6) | B.11 | |
| R6 | Open flags, `FlushAsync` | Device writes and flushes (B.3) | No FUA on the devices used | Latency, devices with FUA, power loss (Q12) |
| R7 | | Device writes and flushes (B.3) | | Latency, extra bytes written (Q13) |
| R8 | | One file (B.7) | Flushes per batch (B.15) | Creation time, effect on log writes (Q14) |
| R9 | Submit thread, barrier | | | Duration of an `open`, memory, startup time (Q15) |
| R10 | Log batches, buffers | Flushes per write (B.3) | | Gain for batches larger than one buffer |

# Appendix F. Small-installations review

This appendix answers `fileset-pdisk-small-installations-review.md`. That review did not change revision 4 by itself. The decisions below are the corrections required before the format is frozen or R4 is promised. They do not replace D1 to D12.

## F.1 Decisions

| Remark | Result | Decision |
|---|---|---|
| Quota examples in §§10.2–10.4 | Accepted | Usable space must stay **strictly above** the YELLOW boundary. Examples, U12 and QT1 use `free > Y(P)`, owner weights, unspent static reserve and the damped pool. A quota or BSC colour is not a synchronous write barrier. |
| **A** Durable deletion | Accepted | A chunk file is unlinked, wiped or reused only after both: no recoverable owner, and no live I/O, open or pin from the old incarnation. `KillOwner` / `ForceDeleteChunk` wait for the SysLog restore point. A crash on either side of that restore point must replay without a missing file. |
| **B** Logical log exhaustion | Accepted | Physical reservation of the `log` file does not make a full log safe. Reserve space for an accepted record **before** mutating commit or deletion state, or roll the mutation back. Records that advance `FirstLsnToKeep` or delete chunks must still be writable at the margin. `L ≥ 8` is not enough: validate `L` against cut parameters and active owners. `L = 8` with `b = 3` is rejected. |
| **C** Startup durability | Accepted | File size is not proof of durability. Surviving free files and `data/` are synced, or discarded and recreated, before reuse. Geometry and fixed files are checked before SysLog replay. Unexplained holes in fixed or owned files refuse the start. Format and layout are taken from the same replica; repair waits until validation, and never runs in read-only mode. |
| **D** Directory ownership | Accepted | One exclusive lock is taken before validation or destruction and held across format, re-encryption and metadata hand-off. Ambiguous reads never start cleanup. The half-slot metadata limit applies to every update. `disk format` does not silently obliterate. F8 restores configuration, not the data of a one-node `none` group. |
| **E** Reserved vs granted | Accepted | Admission charges `P`. A grant uses only durable READY files. `growth` is a forecast. Creating, retiring, WIPING and unreclaimed files stay charged. Broker grants use a versioned sample. Zero free counts use checked comparisons. |
| **F** Compaction capacity | Accepted | Twelve READY files are not twelve chunks of compaction capacity. A planned job that needs more chunks than remain above the floor waits or fails deterministically. S1 states the READY precondition. After depletion, data stay readable and writes resume after space is freed. |
| **G** Descriptors and recovery | Accepted | A delayed open counts against the chunk lifetime and checks the incarnation. For the first bounded profile, keep every needed file open if the configured bound fits, and refuse a configuration that cannot. Shred and WIPING never run together on one index. |
| **H** Failure classification | Accepted | Classify by operation. `ENOSPC`/`EDQUOT` while preparing unissued space withhold that file and stop growth. A fatal sync fails the device and publishes none of the batch. A failed write to an owned chunk, log, SysLog or metadata is an I/O error, not a refused reservation. |
| Smaller implementation plan | Accepted as order, not as a change of R1–R3 | Keep the directory design. Use a bounded profile as an internal milestone: one capacity source, fixed geometry, files kept open, no weighted sharing and no fd eviction at first. Do not publish an intermediate on-disk format. P1 includes range enforcement, metadata placement and the format flag. |
| 8 GiB `mirror-3-dc` experiment | Accepted as the first feasibility check | Before freezing the format, measure the current file backend, then the earliest FileSet prototype, on three nodes with 8 GiB per node shared by three PDisks and 1 GiB of live data. If 32 MiB chunks miss the budget, test 16 MiB under the same limit. |

## F.2 Implementation order after this review

1. Finish independently reviewable P0 fixes and measurements, including the 8 GiB experiment on the current file backend.
2. Make P1 self-consistent: layout, range checks, metadata placement, directory lock, startup geometry, format flag off by default.
3. Implement allocation, deletion barriers, log admission and recovery together.
4. Add shared-space accounting and the emergency reserve before promising a full-filesystem run.
5. Keep NodeWarden, VDisk refusal handling and observability as small hooks. Do not change DSProxy or BSC unless a test shows a need.

P0.9 remains required for FileSet. Changing the log refusal policy of every block device is not required to land the FileSet format; that shared change stays independently reviewable.

## F.3 What stays open

The 8 GiB experiment is a target, not a demonstrated capacity. Q2 (16 MiB chunks), Q12 to Q15, and long-outage capacity stay open until measured. A fully allocated regular file remains the smaller alternative when the operator can reserve the whole size and does not need to return space.

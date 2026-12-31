# FileSet PDisk, revision 4: review for small installations

Reviewed [the specification and plan](fileset-pdisk-spec.md) at `65517ff850c7`
in [PR #72](https://github.com/zinal/ydb_fork/pull/72), against the code at
`816105563049`. This is a review of the design, not of an implementation.
Section numbers refer to Part 1 unless noted. The [previous review](fileset-pdisk-review-remarks.md)
concerns revision 3. Its R1–R10 are not the requirements R1–R13 below.

**Recommendation: separate the need for a small PDisk from the need to give
space back to other applications.** For a stable database of a few GiB with a
known upper bound, first test one fully allocated regular file of the required
size. For a shared volume where that reservation is too expensive, FileSet is
useful even at low write rates. Its benefits are reclaiming whole chunks and
refusing growth before an acknowledged write depends on unallocated space.
It does not reduce the size of a live VDisk, make a single copy redundant, or
guarantee progress on a full filesystem. Do not freeze the format or promise
R4 before resolving the recovery and log issues below.

## 1. What the small installation actually pays

There are three different sizes: logical table bytes, allocated PDisk chunks,
and filesystem blocks. Low updates per second do not imply low cumulative
writes. For example, one 4 KiB update per second is about **10 GiB of input in
30 days**, even if it always replaces the same row. This is neither a device
write estimate nor a prediction of file growth. Log rotation, compaction and
reuse determine which offsets are written. A sparse file retains blocks at
previously touched offsets; FileSet returns space only after **whole** chunks
are freed, and only above the READY target. A few bytes changed in a mostly
live chunk do not save 32 MiB.

The following is arithmetic, **not a FileSet benchmark**. Use §§5.7, 6.2 and
Appendix C: one PDisk, two VDisks, 256 GiB logical, 32 MiB physical chunks,
17 log chunks. Fixed files cost about 580 MiB; 16–20 READY files cost another
512–640 MiB. For `U` occupied data chunks the steady-state estimate in MiB is
`580 + 32 × (U + READY)`. It excludes filesystem metadata, transient creation,
pending deletion and the reservation for other applications.

| Illustrative state | U | Allocated with READY replenished |
|---|---:|---:|
| No data chunks | 0 | 1.07–1.19 GiB |
| After the drop in §3.8 | 11 | 1.41–1.54 GiB |
| 52.5 MB table in §3.8 | 25 | 1.85–1.97 GiB |
| Just after the 1.28 GB load in §3.8 | 101 | 4.22–4.35 GiB |

The last three rows **reuse chunk counts**, not byte measurements. Appendix
B.1 used `ydbd` 25.2.1.26, 34 MiB chunks and a different log policy. Its sparse
file still used about 4 GiB after the drop. FileSet could be larger during the
load yet release roughly `90 × 32 MiB = 2.81 GiB` afterwards at equal READY
levels. The observed delay was minutes, not the duration of `unlink`. With
three PDisks per node the idle floor alone is **3.20–3.57 GiB per node**.
Do not count READY twice: the files occupy blocks but are part of `P`.

### How much space for 1–5 GiB?

For `none`, one static and one database VDisk, take the draft's provisional
floor `8 + 16`, overhead `O = 2.5` and `Y(P) = max(16, floor(0.08 × P))`.
To stay **strictly before** YELLOW in the shared pool, find the first integer
`P ≥ 64` such that `P − 24 − ceil(80 × data_GiB) ≥ Y(P) + 1`. Here 80 is
`2.5 × 1024 / 32`. These are optimistic planning bounds, not guaranteed quotas.

| Logical data | P (chunks) | Y(P) | Fixed files + P, before filesystem reserves |
|---:|---:|---:|---:|
| 0.5 GiB | 81 | 16 | 3.10 GiB |
| 1 GiB | 121 | 16 | 4.35 GiB |
| 2 GiB | 201 | 16 | 6.85 GiB |
| 3 GiB | 287 | 22 | 9.54 GiB |
| 5 GiB | 461 | 36 | 14.97 GiB |

The last column is a **capacity budget**, not current allocated blocks. Add
other users, unavailable blocks, the broker reserve, rounding and a measured
margin for bursts, compaction and quota reporting lag. On 10 GiB with 1 GiB
already used and 512 MiB reserved, even before damping, only 253 chunks fit:
about 2.60 GiB of logical data by this model, not 3 GiB. The 64-chunk minimum
allows only 23 chunks above the floors and strictly before YELLOW, or about
0.29 GiB logical. For `mirror-3-dc`, the 20 GiB/node example in §10.3 drops
from about 4.9 GiB to 2.4 GiB **per cluster** under the long-outage assumption.
Do not use `none` as a production availability recommendation.

**Correct §§10.2–10.4, U12 and QT1.** The examples subtract YELLOW itself;
`TQuotaRecord::EstimateSpaceColor` already returns YELLOW at equality.
At `P = 365`, using 312 chunks plus 24 leaves exactly 29, not more than 29.
With the default static reserve of 25‰, a static owner using 8 of its 9
reserved chunks can hide one more from the dynamic owner. Use actual owner
weights, colour border, unspent static reserve and the damped pool, not just
raw bytes. Define a nonnegative per-group share in **bytes** for each VDisk;
the sum of shares on each PDisk must fit its usable budget across all groups
and databases. Take the minimum within each group, apply that group's
redundancy once, then sum. Do not promise every database the same spare
capacity. Report assumptions and the limiting PDisk. QT1/QT2 need a bounded
workload and reporting delay: a quota or a BSC colour is not a synchronous
write barrier, particularly for root/static groups (§3.7).

Sources: [colour limits](blobstorage_pdisk_color_limits.h),
[quota comparisons](blobstorage_pdisk_quota_record.h#L165-L220),
[static reserve and owner colours](blobstorage_pdisk_chunk_tracker.h#L720-L765),
[controls](../../protos/config.proto#L2390-L2423).

## 2. Issues to resolve before implementation

### A. Returning a chunk to the keeper is not proof of durable deletion

**Blocking, D3, §§6.5–6.7, P3.5.** Normal deletion runs through
[`OnLogCommitDone` and `DeleteChunk`](blobstorage_pdisk_impl_log.cpp#L1467-L1520).
But [`KillOwner`](blobstorage_pdisk_impl.cpp#L3008-L3159) can call
`ForceDeleteChunk` on a committed chunk **before** `WriteSysLogRestorePoint`.
[`ReturnChunkToFreeList`](blobstorage_pdisk_impl.cpp#L2527-L2532) has no
durability argument. A worker that unlinks, wipes or reassigns that chunk
immediately can race a crash. The previous restore point may still name the
old owner. Draining outstanding reads alone does not close this window.

Specify two independent conditions: no recoverable owner **and** no live I/O,
open in progress or pin from the old incarnation. Hold a retiring index out of
all allocatable lists until both hold. For `Slay`/`Harakiri`, release it on
successful completion of the corresponding SysLog update, including the
quarantine path; on failure leave the file for replay. A never-committed
reservation with no commit in flight needs no new log record. Preserve the
[`ReleaseUncommittedChunks`](blobstorage_pdisk_impl.cpp#L2555-L2601) checks.
Test a crash on both sides of the restore point, with and without outstanding
I/O, immediate reuse, a full READY pool and shred enabled. Replay must never
require a file already removed or overwritten.

### B. A reserved log file solves physical ENOSPC, not logical log exhaustion

**Blocking, R4, §§3.5, 7.1, 8.4, 12.2, P0.8–9.** The last eighth is reserved
for flush/restart only. Once at that margin with no normally allocatable
chunk, even the record advancing `FirstLsnToKeep` can be refused. A restart
that consumes a sector without switching chunks need not help. The
[VDisk skeleton](../vdisk/skeleton/blobstorage_skeleton.cpp#L2372-L2388)
checks `TEvLogResult` before confirming its LSN;
[`CheckPDiskResponse`](../vdisk/common/vdisk_context.h#L134-L147) treats
`OUT_OF_SPACE` as a PDisk error. P0.8 changes **chunk reservations**, not this
path. “Process stays up”, “PDisk restarts” and “VDisk can cut the log” are
three different acceptance criteria.

There is also a concrete rollback problem. In
[`ProcessLogWriteBatch`](blobstorage_pdisk_impl_log.cpp#L927-L975),
[`BeforeLoggingCommitRecord`](blobstorage_pdisk_impl_log.cpp#L1235-L1356)
increments `CommitsInProgress` and changes deletion states before `LogWrite`
can reject preallocation. [`TCompletionLogWrite::Exec`](blobstorage_pdisk_completion_impl.cpp#L17-L30)
schedules `TLogCommitDone` only on success. Adding an earlier refusal boundary
without undoing those changes can strand reservations and deletions. A blind
retry at VDisk level is not a fix.

* Reserve log space for accepted work **before** mutating commit state, or
  specify a complete rollback per rejected record in a mixed batch. Preserve
  LSN order and exactly one result. Cover commit, delete and decommit.
* Budget separately for finishing accepted batches, restart and records that
  actually enable a cut. Bound outstanding work and the required cut records
  per owner; throttle ordinary input early. If an owner pins the log forever,
  specify the degraded state and operator action. Limit R4 to physical
  exhaustion with intact reservations and stated progress assumptions.
* Extend I18/S6: at the exact margin, with static and dynamic owners, try a
  real cut **before and after** restart, then complete a client write. Also
  reject a commit in the middle of a batch and compare state to replay,
  including counters, quarantine, charges and a new `YardInit`. B.13's
  sector model does not exercise these actors.

**The allowed minimum is inconsistent.** At `L = 8`, `b = 3` leaves **5**,
not the 8 common chunks of Appendix C. With `MakeLogLimits` and the
[strictly increasing boundaries](blobstorage_pdisk_quota_record.h#L104-L117),
BLACK through YELLOW are `0,1,2,3,4,5`. Even an empty common pool is YELLOW.
At `L = 16`, CYAN starts at 5 used, not after the default cut threshold plus
one. Validate `L` against the configured cut parameters and supported active
owner count, not just `L ≥ 8`. For 1–3 owners with defaults, 17 is a lower
bound, not proof of burst capacity. Define the missing table entries (e.g.
5–7 owners) by an algorithm. Revalidate slot-count increases on an already
formatted disk; [`AskVDisksToCutLogs`](blobstorage_pdisk_impl.cpp#L766-L788)
uses **active** owners, not format-time slots. Allow undersized pools only in
negative tests.

### C. Startup must not infer durability or intact contents from file size

**Blocking, §§5.3–5.5, 6.3, 6.6, 7.3, P1.2/P3.6.**

1. A process may die after `fallocate` but before file or directory `fsync`.
   The next process can see a complete free file and promote it to READY.
   A second, power-loss crash can then lose its name after a commit. Recheck
   and sync surviving free files and their directory before reuse, or discard
   and recreate them under the normal protocol. Do not promote a failed sync
   by retrying it on an unchanged file. Test **process crash → restart →
   grant/commit → power loss** without an intervening global sync.
2. Check geometry and fixed files **before** relying on SysLog or common-log
   replay. Validate `S`, `L`, `M`, `N`, sector alignment, checked arithmetic,
   exact lengths, and that the log head and every next reference lie in
   `[S,S+L)`. [Today's log-head check](blobstorage_pdisk_impl_log.cpp#L319-L330)
   only excludes system and out-of-disk indices. Reject a user commit into a
   service range. A damaged on-disk reference must give a startup error,
   not the assertion in §5.4 or access to an unattached file.
3. `fallocate` can restore a reservation, **not missing data**. A hole in
   a previously written log could look like its end and change the inferred
   ownership set. Never delete “orphans” after an uncertain replay. Distinguish
   shared but readable extents from holes of unknown origin. For v1 reject
   unexplained holes in fixed or owned files; require a validated offline
   copy/restore for exceptions. Fully mapped unwritten extents in new data
   chunks are not holes. After unsharing, sync and recheck the whole range
   (including multi-page FIEMAP results). Test a hole in the middle of a live
   log and in an owned data file, not only a sparse copy of unused space.
4. [`ReadChunk0Format`](blobstorage_pdisk_impl.cpp#L214-L298) can repair bad
   replicas during the read, before the actor checks GUID and completeness.
   Select a consistent **pair** of format and layout from the same replica,
   reject conflicting valid geometries, and defer repair until validation.
   Never repair in read-only mode. Test I11 with one bad replica and U3 with
   a good format but bad layout; cover mixed unfinished/final replicas after
   a failed final write. A failed write does not prove no replica reached disk.

### D. Define one owner of the directory and one source of metadata

**Blocking, §§5.1, 11.3–11.4, 14, P1/P5.** The [actor stops the PDisk and
starts a separate formatter or re-encryption worker](blobstorage_pdisk_actor.cpp#L426-L549).
`Stop()` [stops device I/O](blobstorage_pdisk_impl.cpp#L400-L420). Specify
who keeps the directory lock across read, worker hand-off and reopen. Dropping
it permits a competing writer to change the metadata between read and format;
independently locking it again while still held can block the worker itself.
Pass a single locked directory handle through the operation. Lock **before**
validation/destructive steps, including CLI operations. Recheck identity and
reject unexpected file types, multiply linked files, nested mounts or another
filesystem under `data/`; otherwise `flock`, private ownership and the broker's
single `st_dev` assumption do not describe the files being changed.

* Separate genuinely unformatted, interrupted format, unsupported version,
  wrong key and I/O error. “Unreadable + `unformatted` → format” is too broad.
  Never start destructive cleanup on an ambiguous read. Define precedence
  when `system` is complete but `unformatted` remains and `MetadataOnly`
  writes a newer configuration. Do not later fall back to the stale copy.
  Hold the first writable start until removal is durable. `MetadataOnly` and
  read-only are different modes: the former must support guarded metadata
  writes without normal log initialization or growth; the latter writes nothing.
* Apply the half-slot limit to **every** metadata update, not just format.
  [`HandleNextWriteMetadata`](blobstorage_pdisk_impl_metadata.cpp#L635-L750)
  checks available slots, not half the total. With two empty slots a two-slot
  first write could leave none for its successor. Before format, a single
  payload can likewise fill most of `unformatted`. Define limits including
  headers and alignment, preserve guarded-write semantics, and test two
  successive maximum-size writes plus one byte over, before and after format.
* `disk format` first running `obliterate` cannot provide the non-destructive
  oversize failure of I19. Separate explicit destruction from automatic first
  format in F3/DR2. Never delete unknown entries merely because they are in
  `data/`. Test interrupted preparation, competing open/format and loss of
  the last directory sync. **F8 restores configuration, not the data of a
  single-node `none` group.** Require an independent verified data backup or
  migration before obliteration; test restoration of rows separately.

## 3. Space accounting and progress

### E. Define what is reserved, granted and merely estimated

**High, §§6.2–6.4, 7.4, 8, P3–4.** Keep two checks: logical admission against
`P` and physical grant from durable READY files. `growth` is a forecast, not a
lease on space other programs can take. Make the following invariants executable:

* `used + waiting ≤ P` after processing a resize; charge once on admission,
  convert that charge on grant, release it once on failure. Today
  [`PopOwnerFreeChunks`](blobstorage_pdisk_keeper.h#L121-L156) both charges
  and pops; split these operations. Assign nonces only on actual allocation.
  Preserve cookie, purpose, bound, housekeeping flag and owner round. Discard
  stale worker results after cancellation/reuse. `GetUsedChunks` scans the
  [owner IDs](blobstorage_pdisk_impl.cpp#L691-L716); waiting has none. Report
  pending separately or define which totals include it.
* Account for creating, retiring, WIPING and locked files, as well as space
  not yet reclaimed after unlink. At `physical_limit`, moving a file out of `used`
  into WIPING removes it from §8.1's cap calculation. With ample space on
  the volume another file can be created **above** the limit. Keep a physical
  charge until release; distinguish a payload cap from actual filesystem
  blocks and overhead. Define whether `physical_limit` below the minimum
  rejects initial formatting. Enforce both logical and physical minima,
  including `N ≥ S+L+M+64`, the temporary metadata file and the common reserve.
* Serialize batch grants and reconcile them with a **versioned sample**.
  If the broker reads free bytes, then `fallocate` returns, then it reads
  `pending = 0`, it can spend the same bytes twice. The reverse ordering can
  suppress growth. Directory and mount samples are not atomic either. Debit
  bytes and inodes at grant; retire the debit only against a sample known to
  follow completion. Bound the sum of issued grants, not stale reports at
  every instant. Test these interleavings, a partially failed batch, delayed
  XFS release and multiple directories sharing one project quota. Use distinct
  quota domains or document the latter as best effort. M9's equal bytes only
  hold when weights match and neither inodes nor individual caps bind.
* Cover `P = used = READY = 0`. Subtracting one from an unsigned free count
  wraps in [allocation](blobstorage_pdisk_impl.cpp#L1600),
  [locks](blobstorage_pdisk_impl.cpp#L1345) and the
  [arbiter](blobstorage_pdisk_impl.cpp#L2094). Use checked comparisons.
  [`CalculateOccupancy`](blobstorage_pdisk_color_limits.h#L37-L39) divides
  by total; floors can exceed a tiny total. Specify finite, consistent
  occupancy at zero and below the floors. Only **shared** free is nonnegative:
  personal free can be negative after redistribution. `ForceHardLimit`
  publishes several atomics separately; a reader can combine the new limit
  with old free space. Publish a coherent snapshot for reports or explicitly
  tolerate stale observations, never use them to grant space.

### F. Twelve files do not imply twelve chunks of compaction capacity

**High, D8, §§6.2, 6.4, 6.8, 8.4, I13/I17/S1–4.** At 13 READY with no
growth, at most 10 can be spent before the required 3 remain. After recovery
leaves 8, only 5 remain spendable, shared with system writes and the sync log.
At 3 there is no progress requiring a new chunk. A
[planned compaction](../vdisk/hullop/blobstorage_hullcompact.h#L153-L190)
asks for `PlannedChunks` at once. A job needing 6 cannot run with 5, even if
it would release 20. A later retry does not change that inequality.

Define a supported bound on the smallest space-releasing job, or permit a
smaller plan and serialize it under pressure. Include already admitted work,
implicit allocations, locks and shred. A lock must not take the restart or
emergency reserve. A request larger than `ready_chunks_max − floor` must be
able to accumulate files above the target or fail deterministically. Specify
whether an implicit write can bypass an earlier same-class waiter. Map
`Purpose` **and** `RefuseAtColor` to the READY floors: a user write with
a RED refusal bound is not a separate rank. Keep the headroom checks on implicit
allocation too. A maintenance request may legitimately bypass the static
reserve ([`EstimateAllocationColor`](blobstorage_pdisk_chunk_tracker.h#L733-L750)).

Test 5 versus 6 required chunks at READY = 8, and a full filesystem immediately
after format or restart **before** the background refill. S1 cannot promise
13 files where there were zero to start with, or where a configured minimum
of 12 was used. State the precondition or establish the reserve before enabling
ordinary writes. At depletion require readable data, a reason and a tested
path to resume after freeing space, not unconditional GC progress.

### G. File descriptors and background work are part of recovery

**High, §§5.5–5.6, 6.7, P1.7/P3.7.** Count a request waiting for `open`
against the chunk's lifetime before releasing the state lock. Validate its
incarnation on wakeup, close off-thread and drain pins on stop. Otherwise a
late open may serve a reused index. A flush orders submitted I/O only; prove
that no dependent commit can pass a delayed data write. Test a delayed open
with `YardInit`, owner kill, delete, immediate reuse and stop, not just reads.

`READY` cannot mean “always open” with L10's limit of 16, a target of 16–20
and active data. [Shred](blobstorage_pdisk_impl.cpp#L5420-L5478) issues
`PwriteAsync` directly, outside `PreprocessRequest`; it also removes a free
chunk temporarily. Include its pins, unavailable space and return path.
Never queue WIPING and normal shred for the same index. Specify ordering
between the two passes and what to do with incomplete files after a crash.
Keep long scans and wiping from starving creation on the single worker.
For a small first release, avoid cache misses altogether (see below).

### H. Classify failures by operation, not by errno alone

**High, D2/D5, §§6.3, 12.1–12.2, U8/U17.** U8 lets the rest of a batch
become READY after a file fails; §12.2 forbids that for a fatal sync error.
D5 promises no device error for a full filesystem, yet §12.2 explicitly
requires one for `ENOSPC` on an owned chunk. State the narrower contract:

* `ENOSPC` or `EDQUOT` preparing unissued space: withhold that file, stop
  growth and apply backoff. Only independently successful files covered by
  a successful directory sync may be issued. A failed directory sync
  disqualifies the entire batch. Keep failed cleanup charged until reconciled.
* `EIO`, `EROFS` or unsupported sync during preparation: fail the device,
  publish none of the batch. Test a failure on file 2 of 8, not only a
  single file. Distinguish `unlink` failure from failed directory sync after
  unlink: the latter can leave a name that reappears after recovery.
* Short or failed writes, including `EDQUOT`, to an owned chunk, log, SysLog
  or metadata are **not** a refused reservation. Never acknowledge them.
  Report a broken reservation or I/O failure with the operation and file;
  do not claim that `fallocate` protects against external changes or device
  faults. Test submission and completion failures separately. Keep the
  direct, synchronous write policy; a zero-length `FlushAsync` cannot fix
  a failed write.

## 4. Scope and a smaller implementation plan

| Option | What it buys | Change to existing code |
|---|---|---|
| Fully allocated, fixed-size regular file | Predictable bound; no growth or return of blocks | Smallest. Reuse linear I/O, recovery, log and keeper. Provision, sync and verify private allocation; handle setup and I/O errors. No FileSet format. |
| One sparse file with reserved ranges and hole punching | Dynamic footprint, no per-chunk names or fd cache | Medium to high. Still needs durable reservation, protected log space, release barriers, replay, accounting and VDisk refusal handling. |
| Directory, bounded profile | Separate service files and reclamation as requested by R1/R2 | High inside PDisk. Keep one directory per filesystem, fixed geometry and an explicit cap; avoid weighted sharing and fd eviction initially. |
| Full revision 4 | Multiple overcommitted PDisks, mixed geometry and growth | High across PDisk, recovery and integration. Not an interchangeable I/O backend. |

The first two alternatives **change the product requirements**. If R1–R3
are mandatory together, keep the directory design and use the bounded profile
as an internal milestone, not as a claim to have delivered v1. One PDisk per
filesystem also excludes the three-PDisks-per-node mirror example. A fixed
file is not today's sparse default: [`FormatPDisk`](blobstorage_pdisk_tools.cpp#L96-L136)
resizes the file, it does not reserve the blocks. Test provisioning across
format/restart, prohibit reflinks and thin backing, and retain filesystem
headroom. This does not by itself qualify file-backed production deployments.

### Suggested order and boundaries

1. **Measure before choosing the backend (P0.3/P0.6).** Keep generic fixes
   for error handling, commit rollback, restart and format writes independently
   reviewable with reproducing tests on existing PDisks. P0.5 is not a
   dependency if all trim paths are disabled for FileSet. Avoid changing the
   log refusal policy of every block device just to support a small fixed pool.
   P0.9 changes observable behaviour and belongs in B1–B4 even with the flag off.
2. **Make P1 self-consistent.** P1 writes the final layout, yet only P2
   separates log/data ranges and places metadata. Today `InitFormattedMetadata`
   [allocates from the end](blobstorage_pdisk_impl_metadata.cpp#L298-L339),
   and [`InitFreeChunks`](blobstorage_pdisk_impl.cpp#L340-L352) inserts every
   free index. Precreating data files does not prevent the wrong owner using
   a service index. Move minimal range enforcement, metadata placement and
   the default-off format guard from P2/P5 into P1, or keep P1 test-only
   with no public formatter. Do not publish an intermediate on-disk variant.
3. **Keep the common path narrow.** Put geometry, fd ownership and filesystem
   tasks behind a FileSet-specific object; reuse the Linux submission and
   completion code and keep `O_DIRECT | O_SYNC`. For a bounded profile,
   10 GiB / 32 MiB = 320 indices. Budget all open files across the process at
   configuration time, including fixed and temporary handles. Keep them open
   if the bound fits; refuse unsupported configurations before activation.
   This removes the per-I/O miss queue and much of P1.7 without blocking
   the submit thread. Defer sync tuning, parallel creation and LRU eviction.
4. **Implement allocation and recovery together (P2–4).** Keep physical file
   state separate from `CommitState`. Centralize index routing and charge
   conversion in the keeper. Cover [`ProcessReadLogResult`](blobstorage_pdisk_impl_log.cpp#L1712-L1806),
   the [direct log release](blobstorage_pdisk_impl_log.cpp#L1599-L1628),
   locks, quarantine and shred. Count real log use including static and
   restart chunks separately from colour charges (`GetLogChunkCount` today
   counts only `OwnerSystem`). Start with a single capacity source using the
   same grant interface as the later broker. Even a single PDisk on a shared
   volume needs ENOSPC handling and the emergency reserve from day one.
5. **Bound changes outside PDisk.** Keep event types and DSProxy unchanged
   unless the audit shows a need. P0.8 spans replication, full sync and chunk
   keeper; validate backoff, cancellation and release of partial work with
   real VDisks. Log admission in B may be the largest cross-component change.
   NodeWarden needs bootstrap, flags, configuration and slot-change validation;
   document how restart-only limits can actually change on static drives
   given §3.6. Require an explicit error for unsupported DDisk configurations.
   Test both whiteboard and controller metrics: [`WhiteboardReport`](blobstorage_pdisk_impl.cpp#L1911-L2051)
   sends personal VDisk free space as well as PDisk totals.
   [BSC](../../mind/bscontroller/bsc.cpp#L267-L365) uses enforced slot size
   and per-VDisk minima. After shrink one owner can be over its share while
   another reports free space on an exhausted pool. Verify placement, group
   colours and recovery with uneven owners before declaring “no BSC changes”.
   Keep placement automation and automatic quota updates out of the first step.

## 5. Decision experiment for low but nonzero updates

Extend P0.3 and L3/L5/L13. A one-hour latency test and an idle cluster do not
answer whether reclamation pays for the permanent floor.

### Primary acceptance experiment: three-node `mirror-3-dc`, 8 GiB per node

Make this the first feasibility check in P0.3, **before full implementation**.
Use the current file backend to measure VDisk footprint and log demand, then
repeat on the earliest FileSet prototype with shared-space accounting. Only
the prototype can demonstrate reclamation and safe operation within the limit.

* **Layout:** three nodes, one realm per node. Each node has one independent
  **8 GiB filesystem shared by three PDisks**, each configured for 10 GiB
  logical capacity. Use nine PDisks in total, with one static and one database
  VDisk on each. Include service files and reserves in the 8 GiB budget.
* **Workload:** load **1 GiB of live user data across the cluster**, before
  replication. Overwrite existing keys continuously at 1 and 10 updates/s
  in separate runs, keeping the live size constant. Observe at least three
  log cuts and compactions, restart one node under load, let it catch up and
  verify the latest acknowledged values against the workload's reference data.
* **Pass criteria:** the cluster bootstraps and reaches the target on all
  three filesystems without reducing reserves or adding storage. Writes
  continue without space refusals or terminal disk errors, compaction and
  log cutting keep making progress, and redundancy is restored without manual
  cleanup. Record peak and settled usage, minimum free blocks and worst space
  colour **per node and PDisk**; a cluster average can hide a full node.

**This is a target, not a demonstrated capacity.** With 32 MiB chunks the
§10.2 model needs about `ceil(1024 × 3 × 2.5 / (9 × 32)) = 27` data chunks
per PDisk in normal operation. Adding 24 for the VDisk floors and 17 to stay
above YELLOW gives 68 per PDisk. With about 577 MiB of fixed files per PDisk
and 512 MiB reserved per filesystem, that is **8.56 GiB per node** before
filesystem overhead. If the default profile falls short, report the limiting
resource and test the 16 MiB candidate (Q2) under the same 8 GiB limit before
freezing the format. A brief restart does not establish long-outage capacity.

### Additional comparisons

* On the same build, filesystem and device, compare the current sparse file,
  a fully allocated file, then the prototype. Hold **physical** chunk size,
  slots, flags, redundancy and durability constant where possible. Include
  the real small-disk defaults as a separate control. P0.3's `>200 GiB`
  experiment bypasses log interpolation but also exceeds the
  [80 GiB tiny-disk boundary](blobstorage_pdisk_data.h#L47-L66).
  Set **both** `MaxCommonLogChunksSSD = 14` and `CommonStaticLogChunks = 3`
  for an SSD with a static owner at reset, and verify the actual split
  ([NodeWarden](../nodewarden/node_warden_pdisk.cpp#L123-L137),
  [tracker](blobstorage_pdisk_chunk_tracker.h#L365-L389)). Record
  `EnableTinyDisks`, heap mode, colour floors and compaction settings.
  This approximates the policy; it cannot reproduce a hard file boundary.
* Load 50 MiB, 1 GiB and 3 GiB of live data; use small rows and a separate
  mixed-size/huge-blob case. Compare idle, uniform overwrites and a hot set
  at 1 and 10 updates/s, deletes with replacement, then a burst and a drop.
  Run through several **observed** log cuts and compactions, recording bytes
  overwritten relative to live size. Repeat with external space pressure,
  restart at the peak and recovery after the neighbour frees space.
* Report peak and settled allocated blocks (`st_blocks × 512`, not `st_size`),
  `f_bavail`, occupied/READY/retiring chunks, largest compaction request,
  log high-water mark and cut delay, time to return blocks and resume writes,
  p99 commit latency, device bytes per logical byte and idle bytes/hour.
  Verify acknowledged rows after restart. Retain workload, config and seeds
  with results; the B.11/B.13 models are not in this PR.
* **Decision:** if a fixed private file fits the operating budget at peak
  and no other workload needs the idle space, prefer it. If the sparse
  footprint keeps growing at constant live size or post-burst reclamation
  matters, compare the measured savings with FileSet's permanent floor and
  latency. Require no lost acknowledgements, no terminal VDisk error from
  physical exhaustion and successful resumption in the supported envelope.
  Only pay for multi-PDisk coordination if that deployment is actually needed.

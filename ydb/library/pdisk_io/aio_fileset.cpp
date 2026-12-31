#include "aio_fileset.h"
#include "aio_completion.h"
#include "filesystem_ops.h"
#include "fileset_lock.h"

#include <library/cpp/containers/stack_vector/stack_vec.h>
#include <util/generic/hash.h>
#include <util/string/builder.h>
#include <util/system/file.h>
#include <util/system/mutex.h>

#include <cstdio>
#include <fcntl.h>
#include <libaio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace NKikimr::NPDisk {

bool IsFileSetPath(const TString& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

namespace {

struct TFileSetIoOperation : iocb, IAsyncIoOperation {
    void* Cookie;
    ICallback* Callback = nullptr;
    TReqId ReqId;
    NWilson::TTraceId TraceId;
    bool IsTrim = false;
    ui32 ChunkIdx = Max<ui32>();

    TFileSetIoOperation(void* cookie, TReqId reqId, NWilson::TTraceId* traceId)
        : Cookie(cookie)
        , ReqId(reqId)
        , TraceId(traceId ? std::move(*traceId) : NWilson::TTraceId())
    {}

    void* GetCookie() override { return Cookie; }
    NWilson::TTraceId* GetTraceIdPtr() override { return &TraceId; }
    void* GetData() override { return u.c.buf; }
    ui64 GetOffset() override { return u.c.offset; }
    ui64 GetSize() override { return u.c.nbytes; }
    TReqId GetReqId() override { return ReqId; }

    EType GetType() override {
        switch (aio_lio_opcode) {
            case IO_CMD_PWRITE: return IsTrim ? EType::PTrim : EType::PWrite;
            case IO_CMD_PREAD: return EType::PRead;
            default: return EType::PRead;
        }
    }

    void SetCallback(ICallback* callback) override { Callback = callback; }
    void ExecCallback(TAsyncIoOperationResult* result) override { Callback->Exec(result); }
};

class TAsyncIoContextFileSet : public IAsyncIoContext, public IFileSetControl {
public:
    TAsyncIoContextFileSet(const TString& path, ui32 pDiskId, TDeviceMode::TFlags /*flags*/)
        : Path(path)
        , PDiskInfo(path, pDiskId, "fileset")
        , Ops(DefaultFilesystemOps())
    {}

    ~TAsyncIoContextFileSet() override {
        Destroy();
    }

    IFileSetControl* GetFileSetControl() override {
        return this;
    }

    TString GetErrorReason() const override {
        return ErrorReason;
    }

    IAsyncIoOperation* CreateAsyncIoOperation(void* cookie, TReqId reqId, NWilson::TTraceId* traceId) override {
        return new TFileSetIoOperation(cookie, reqId, traceId);
    }

    void DestroyAsyncIoOperation(IAsyncIoOperation* operation) override {
        auto* op = static_cast<TFileSetIoOperation*>(operation);
        if (op->ChunkIdx != Max<ui32>()) {
            ReleaseRef(op->ChunkIdx);
        }
        delete op;
    }

    EIoResult Destroy() override {
        TGuard<TMutex> g(Mutex);
        for (auto& [idx, file] : DataFiles) {
            if (file.Fd >= 0) {
                Ops.Close(file.Fd);
                file.Fd = -1;
            }
        }
        DataFiles.clear();
        CloseFixed();
        if (IoContext) {
            io_destroy(IoContext);
            IoContext = nullptr;
        }
        if (DirFd >= 0) {
            Ops.Close(DirFd);
            DirFd = -1;
        }
        if (LockHeld) {
            TFileSetDirectoryLock::Release(Path);
            LockHeld = false;
        }
        return EIoResult::Ok;
    }

    i64 GetEvents(ui64 minEvents, ui64 maxEvents, TAsyncIoOperationResult* events, TDuration timeout) override {
        TStackVec<io_event, 64> ioEvents;
        ioEvents.resize(maxEvents);
        struct timespec ts;
        ts.tv_sec = timeout.Seconds();
        ts.tv_nsec = timeout.NanoSecondsOfSecond();
        int ret = io_getevents(IoContext, minEvents, maxEvents, ioEvents.data(), timeout == TDuration::Max() ? nullptr : &ts);
        if (ret < 0) {
            LastErrno = -ret;
            return -static_cast<i64>(MapErrno(-ret));
        }
        for (int i = 0; i < ret; ++i) {
            auto* op = static_cast<TFileSetIoOperation*>(ioEvents[i].obj);
#if defined(__has_feature)
#    if __has_feature(thread_sanitizer)
            // Thread Sanitizer does not consider io_submit / io_getevents synchronization.
            AtomicLoad((char*)op);
#    endif
#endif
            events[i].Operation = op;
            events[i].Result = ioEvents[i].res < 0 ? MapErrno(-ioEvents[i].res) : EIoResult::Ok;
            if (op->GetSize() && events[i].Result == EIoResult::Ok &&
                static_cast<ui64>(ioEvents[i].res) != op->GetSize()) {
                events[i].Result = EIoResult::IOError;
            }
            op->ExecCallback(&events[i]);
        }
        return ret;
    }

    void PreparePRead(IAsyncIoOperation* op, void* destination, size_t size, size_t offset) override {
        Prepare(op, destination, size, offset, false);
    }

    void PreparePWrite(IAsyncIoOperation* op, const void* source, size_t size, size_t offset) override {
        Prepare(op, const_cast<void*>(source), size, offset, true);
    }

    void PreparePTrim(IAsyncIoOperation* op, ui64 size, ui64 offset) override {
        PreparePWrite(op, nullptr, size, offset);
        static_cast<TFileSetIoOperation*>(op)->IsTrim = true;
    }

    bool DoTrim(IAsyncIoOperation*) override {
        return false;
    }

    EIoResult Setup(ui64 maxEvents, bool doLock) override {
        struct stat st;
        if (Ops.Stat(Path, st) || !S_ISDIR(st.st_mode)) {
            LastErrno = ENOENT;
            ErrorReason = "FileSet path is not a directory";
            return EIoResult::FileOpenError;
        }
        int fd = -1;
        if (int err = Ops.Open(Path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, fd)) {
            LastErrno = err;
            ErrorReason = TStringBuilder() << "cannot open FileSet directory, errno# " << err;
            return EIoResult::FileOpenError;
        }
        DirFd = fd;
        if (doLock) {
            TString lockError;
            if (!TFileSetDirectoryLock::Acquire(Path, lockError)) {
                LastErrno = EWOULDBLOCK;
                ErrorReason = lockError ? lockError : TString("cannot lock FileSet directory");
                Ops.Close(DirFd);
                DirFd = -1;
                return EIoResult::FileLockError;
            }
            LockHeld = true;
        }
        int rc = io_setup(maxEvents, &IoContext);
        if (rc < 0) {
            LastErrno = -rc;
            ErrorReason = "io_setup failed";
            if (LockHeld) {
                TFileSetDirectoryLock::Release(Path);
                LockHeld = false;
            }
            return MapErrno(-rc);
        }
        DetectMode();
        return EIoResult::Ok;
    }

    void InitializeMonitoring(TPDiskMon&) override {}

    EIoResult Submit(IAsyncIoOperation* op, ICallback* callback) override {
        op->SetCallback(callback);
        iocb* ios[1] = {static_cast<iocb*>(static_cast<TFileSetIoOperation*>(op))};
#if defined(__has_feature)
#    if __has_feature(thread_sanitizer)
        // Thread Sanitizer does not consider io_submit / io_getevents synchronization.
        AtomicStore((char*)op, *(char*)op);
#    endif
#endif
        int ret = io_submit(IoContext, 1, ios);
        if (ret < 0) {
            LastErrno = -ret;
            return MapErrno(-ret);
        }
        if (ret == 0) {
            return EIoResult::TryAgain;
        }
        return EIoResult::Ok;
    }

    void SetActorSystem(TActorSystem* actorSystem) override {
        ActorSystem = actorSystem;
    }

    int GetLastErrno() override {
        return LastErrno;
    }

    TString GetPDiskInfo() override {
        return PDiskInfo.Str();
    }

    TFileHandle* GetFileHandle() override {
        return nullptr;
    }

    void OnAsyncIoOperationCompletion(IAsyncIoOperation*) override {}

    bool UseUnformatted() override {
        if (!HasFile("unformatted")) {
            return false;
        }
        Mode = EMode::Unformatted;
        OpenFixed("unformatted", UnformattedFd);
        return UnformattedFd >= 0;
    }

    ui64 GetUnformattedSize() const override {
        return UnformattedSize;
    }

    int CreateFixedFiles(const TFileSetGeometry& geometry) override {
        Geometry = geometry;
        if (int err = CreateSizedFile("system", geometry.SystemFileSize)) {
            return err;
        }
        ui64 metadataSize = ui64(geometry.MetadataChunks) * geometry.ChunkSize;
        if (int err = CreateSizedFile("metadata", metadataSize)) {
            return err;
        }
        ui64 logSize = ui64(geometry.LogChunks) * geometry.ChunkSize;
        if (int err = CreateSizedFile("log", logSize)) {
            return err;
        }
        TString dataDir = Path + "/data";
        if (int err = Ops.Mkdir(dataDir, 0700)) {
            return err;
        }
        return SyncDir();
    }

    int RemoveUnformatted() override {
        TString path = Path + "/unformatted";
        if (UnformattedFd >= 0) {
            Ops.Close(UnformattedFd);
            UnformattedFd = -1;
        }
        int err = Ops.Unlink(path);
        if (err && err != ENOENT) {
            return err;
        }
        return SyncDir();
    }

    const TFileSetGeometry& GetGeometry() const override {
        return Geometry;
    }

    TString ValidateLayout(const TFileSetGeometry& geometry) override {
        if (!geometry.ChunkSize || !geometry.SystemChunks || !geometry.LogChunks || !geometry.MetadataChunks) {
            return "FileSet geometry is incomplete";
        }
        if (geometry.LogChunks < 8) {
            return TStringBuilder() << "FileSet log pool is too small: " << geometry.LogChunks;
        }
        if (geometry.TotalChunks < geometry.SystemChunks + geometry.LogChunks + geometry.MetadataChunks + 64) {
            return "FileSet logical size is below the minimum chunk count";
        }
        if (geometry.SystemFileSize != ui64(geometry.SystemChunks) * geometry.ChunkSize) {
            return "FileSet system file size does not match the layout";
        }
        auto checkFixed = [&](const TString& name, ui64 expected) -> TString {
            struct stat st;
            if (Ops.Stat(Path + "/" + name, st) != 0) {
                return TStringBuilder() << "FileSet file is missing: " << name;
            }
            if (!S_ISREG(st.st_mode) || st.st_nlink != 1) {
                return TStringBuilder() << "FileSet file has an unexpected type or link count: " << name;
            }
            if (ui64(st.st_size) != expected) {
                return TStringBuilder() << "FileSet file has the wrong size: " << name;
            }
            int fd = -1;
            if (int err = Ops.Open(Path + "/" + name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0, fd)) {
                return TStringBuilder() << "Cannot open FileSet file " << name << ", errno# " << err;
            }
            bool hasHole = false;
            bool shared = false;
            int err = Ops.Fiemap(fd, hasHole, shared);
            Ops.Close(fd);
            if (err) {
                return TStringBuilder() << "Cannot inspect FileSet file " << name << ", errno# " << err;
            }
            if (hasHole) {
                return TStringBuilder() << "FileSet file has an unexplained hole: " << name;
            }
            return {};
        };
        if (TString err = checkFixed("system", geometry.SystemFileSize)) {
            return err;
        }
        if (TString err = checkFixed("metadata", ui64(geometry.MetadataChunks) * geometry.ChunkSize)) {
            return err;
        }
        if (TString err = checkFixed("log", ui64(geometry.LogChunks) * geometry.ChunkSize)) {
            return err;
        }
        return {};
    }

    void SetLayout(const TFileSetGeometry& geometry) override {
        Geometry = geometry;
        Mode = EMode::Formatted;
        OpenFixed("system", SystemFd);
        OpenFixed("metadata", MetadataFd);
        OpenFixed("log", LogFd);
        TVector<TString> names;
        Ops.Listdir(Path + "/data", names);
        for (const auto& name : names) {
            ui32 idx = 0;
            if (ParseChunkName(name, idx)) {
                OpenChunk(idx);
            }
        }
    }

    void AttachChunk(ui32 chunkIdx, TFileHandle fd) override {
        TGuard<TMutex> g(Mutex);
        auto& file = DataFiles[chunkIdx];
        if (file.Fd >= 0) {
            Ops.Close(file.Fd);
        }
        file.Fd = fd.Release();
        file.Open = file.Fd >= 0;
    }

    void DetachChunk(ui32 chunkIdx, std::function<void()> onClosed) override {
        TGuard<TMutex> g(Mutex);
        auto it = DataFiles.find(chunkIdx);
        if (it == DataFiles.end()) {
            if (onClosed) {
                onClosed();
            }
            return;
        }
        it->second.Detaching = true;
        it->second.OnClosed = std::move(onClosed);
        MaybeClose(chunkIdx);
    }

    bool PinChunk(ui32 chunkIdx) override {
        TGuard<TMutex> g(Mutex);
        auto it = DataFiles.find(chunkIdx);
        if (it == DataFiles.end() || !it->second.Open || it->second.Detaching) {
            return false;
        }
        it->second.Pins++;
        return true;
    }

    void UnpinChunk(ui32 chunkIdx) override {
        TGuard<TMutex> g(Mutex);
        auto it = DataFiles.find(chunkIdx);
        if (it == DataFiles.end() || it->second.Pins == 0) {
            return;
        }
        it->second.Pins--;
        MaybeClose(chunkIdx);
    }

    int OpenChunk(ui32 chunkIdx) override {
        TGuard<TMutex> g(Mutex);
        auto& file = DataFiles[chunkIdx];
        if (file.Open && file.Fd >= 0) {
            return 0;
        }
        TString name = ChunkFileName(chunkIdx);
        int fd = -1;
        int flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW;
#ifdef O_DIRECT
        flags |= O_DIRECT;
#endif
#ifdef O_SYNC
        flags |= O_SYNC;
#endif
        if (int err = Ops.OpenAt(DirFd, TString("data/") + name, flags, 0, fd)) {
            return err;
        }
        file.Fd = fd;
        file.Open = true;
        file.Detaching = false;
        return 0;
    }

private:
    enum class EMode { Opening, Unformatted, Formatted };

    struct TDataFile {
        int Fd = -1;
        bool Open = false;
        bool Detaching = false;
        ui32 Pins = 0;
        ui32 Refs = 0;
        std::function<void()> OnClosed;
    };

    TString Path;
    TPDiskDebugInfo PDiskInfo;
    IFilesystemOps& Ops;
    TActorSystem* ActorSystem = nullptr;
    io_context_t IoContext = nullptr;
    int DirFd = -1;
    bool LockHeld = false;
    int SystemFd = -1;
    int MetadataFd = -1;
    int LogFd = -1;
    int UnformattedFd = -1;
    ui64 UnformattedSize = 0;
    int LastErrno = 0;
    TString ErrorReason;
    EMode Mode = EMode::Opening;
    TFileSetGeometry Geometry;
    TMutex Mutex;
    THashMap<ui32, TDataFile> DataFiles;

    static EIoResult MapErrno(int err) {
        switch (err) {
            case EAGAIN: return EIoResult::TryAgain;
            case EBADF: return EIoResult::BadFileNumber;
            case EFAULT: return EIoResult::BadAddress;
            case EINTR: return EIoResult::InterruptedSystemCall;
            case EINVAL: return EIoResult::InvalidArgument;
            case EIO: return EIoResult::IOError;
            case ENOMEM: return EIoResult::OutOfMemory;
            case ENOSYS: return EIoResult::FunctionNotImplemented;
            case ENOSPC: return EIoResult::NoSpaceLeft;
            case EDQUOT: return EIoResult::QuotaExceeded;
            case EROFS: return EIoResult::ReadOnlyFilesystem;
            case EFBIG: return EIoResult::FileTooBig;
            default: return EIoResult::IOError;
        }
    }

    static TString ChunkFileName(ui32 chunkIdx) {
        char buf[16];
        sprintf(buf, "%08x", chunkIdx);
        return buf;
    }

    static bool ParseChunkName(const TString& name, ui32& idx) {
        if (name.size() != 8) {
            return false;
        }
        char* end = nullptr;
        unsigned long value = strtoul(name.c_str(), &end, 16);
        if (!end || *end) {
            return false;
        }
        idx = static_cast<ui32>(value);
        return true;
    }

    bool HasFile(const TString& name) const {
        struct stat st;
        return Ops.Stat(Path + "/" + name, st) == 0;
    }

    void DetectMode() {
        struct stat st;
        if (Ops.Stat(Path + "/unformatted", st) == 0) {
            UnformattedSize = st.st_size;
        }
        if (Ops.Stat(Path + "/system", st) == 0 && st.st_size >= 96 * 1024) {
            Mode = EMode::Opening;
            OpenFixed("system", SystemFd);
        } else if (UnformattedSize) {
            Mode = EMode::Unformatted;
            OpenFixed("unformatted", UnformattedFd);
        }
    }

    void OpenFixed(const TString& name, int& fd) {
        if (fd >= 0) {
            return;
        }
        int flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW;
#ifdef O_DIRECT
        flags |= O_DIRECT;
#endif
#ifdef O_SYNC
        flags |= O_SYNC;
#endif
        Ops.OpenAt(DirFd, name, flags, 0, fd);
    }

    void CloseFixed() {
        for (int* fd : {&SystemFd, &MetadataFd, &LogFd, &UnformattedFd}) {
            if (*fd >= 0) {
                Ops.Close(*fd);
                *fd = -1;
            }
        }
    }

    int CreateSizedFile(const TString& name, ui64 size) {
        int fd = -1;
        int flags = O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW;
        if (int err = Ops.OpenAt(DirFd, name, flags, 0600, fd)) {
            return err;
        }
        int err = Ops.Fallocate(fd, size);
        if (!err) {
            TVector<char> zeros(1 << 20, 0);
            for (ui64 off = 0; off < size; ) {
                size_t n = Min<ui64>(zeros.size(), size - off);
                if (int werr = Ops.Pwrite(fd, zeros.data(), n, off)) {
                    err = werr;
                    break;
                }
                off += n;
            }
        }
        if (!err) {
            err = Ops.Fsync(fd);
        }
        Ops.Close(fd);
        return err;
    }

    int SyncDir() {
        return DirFd >= 0 ? Ops.Fsync(DirFd) : EBADF;
    }

    bool MapOffset(ui64 offset, ui64 size, int& fd, ui64& fileOffset, ui32& chunkIdx) {
        chunkIdx = Max<ui32>();
        if (Mode == EMode::Unformatted || (Mode == EMode::Opening && SystemFd < 0)) {
            fd = UnformattedFd;
            fileOffset = offset;
            return fd >= 0 && offset + size <= UnformattedSize;
        }
        if (Mode == EMode::Opening) {
            fd = SystemFd;
            fileOffset = offset;
            return fd >= 0 && offset + size <= 96 * 1024;
        }
        const ui64 chunkSize = Geometry.ChunkSize;
        if (!chunkSize) {
            return false;
        }
        ui32 chunk = offset / chunkSize;
        ui64 inChunk = offset % chunkSize;
        if (size && inChunk + size > chunkSize && chunk + 1 < Geometry.SystemChunks + Geometry.LogChunks + Geometry.MetadataChunks) {
            // Requests may cross chunk boundaries inside a fixed file, but not leave the file.
        }
        if (chunk < Geometry.SystemChunks) {
            fd = SystemFd;
            fileOffset = offset;
            return fd >= 0 && offset + size <= Geometry.SystemFileSize;
        }
        ui32 logBegin = Geometry.SystemChunks;
        ui32 metaBegin = logBegin + Geometry.LogChunks;
        ui32 dataBegin = metaBegin + Geometry.MetadataChunks;
        if (chunk < metaBegin) {
            fd = LogFd;
            fileOffset = offset - ui64(logBegin) * chunkSize;
            return fd >= 0 && fileOffset + size <= ui64(Geometry.LogChunks) * chunkSize;
        }
        if (chunk < dataBegin) {
            fd = MetadataFd;
            fileOffset = offset - ui64(metaBegin) * chunkSize;
            return fd >= 0 && fileOffset + size <= ui64(Geometry.MetadataChunks) * chunkSize;
        }
        if (inChunk + size > chunkSize && size != 0) {
            return false;
        }
        TGuard<TMutex> g(Mutex);
        auto it = DataFiles.find(chunk);
        if (it == DataFiles.end() || it->second.Fd < 0 || it->second.Detaching) {
            return false;
        }
        fd = it->second.Fd;
        fileOffset = inChunk;
        chunkIdx = chunk;
        it->second.Refs++;
        return true;
    }

    void Prepare(IAsyncIoOperation* raw, void* data, size_t size, size_t offset, bool write) {
        auto* op = static_cast<TFileSetIoOperation*>(raw);
        int fd = -1;
        ui64 fileOffset = 0;
        ui32 chunkIdx = Max<ui32>();
        ui64 mapSize = size ? size : 0;
        ui64 mapOffset = size ? offset : 0;
        if (!MapOffset(mapOffset, mapSize, fd, fileOffset, chunkIdx)) {
            ErrorReason = "FileSet request is outside its file";
            fd = -1;
        }
        op->ChunkIdx = chunkIdx;
        if (write) {
            io_prep_pwrite(op, fd, data, size, fileOffset);
        } else {
            io_prep_pread(op, fd, data, size, fileOffset);
        }
    }

    void ReleaseRef(ui32 chunkIdx) {
        TGuard<TMutex> g(Mutex);
        auto it = DataFiles.find(chunkIdx);
        if (it == DataFiles.end() || it->second.Refs == 0) {
            return;
        }
        it->second.Refs--;
        MaybeClose(chunkIdx);
    }

    void MaybeClose(ui32 chunkIdx) {
        auto it = DataFiles.find(chunkIdx);
        if (it == DataFiles.end()) {
            return;
        }
        auto& file = it->second;
        if (file.Detaching && file.Pins == 0 && file.Refs == 0) {
            if (file.Fd >= 0) {
                Ops.Close(file.Fd);
                file.Fd = -1;
            }
            file.Open = false;
            auto cb = std::move(file.OnClosed);
            DataFiles.erase(it);
            if (cb) {
                cb();
            }
        }
    }
};

} // namespace

std::unique_ptr<IAsyncIoContext> CreateAsyncIoContextFileSet(const TString& path, ui32 pDiskId, TDeviceMode::TFlags flags) {
    return std::make_unique<TAsyncIoContextFileSet>(path, pDiskId, flags);
}

} // namespace NKikimr::NPDisk

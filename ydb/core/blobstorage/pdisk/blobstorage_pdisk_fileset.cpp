#include "blobstorage_pdisk_fileset.h"

#include <ydb/library/pdisk_io/aio_fileset.h>
#include <ydb/library/pdisk_io/filesystem_ops.h>

#include <util/folder/path.h>
#include <util/system/fs.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/vfs.h>

namespace NKikimr {

using namespace NPDisk;

namespace {

IFilesystemOps& Ops() {
    return DefaultFilesystemOps();
}

void CheckRc(int err, const TString& what) {
    if (err) {
        ythrow yexception() << what << " failed, errno# " << err << " strerror# " << strerror(err);
    }
}

void SyncPath(const TString& path) {
    int fd = -1;
    CheckRc(Ops().Open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, fd), "open directory");
    int err = Ops().Fsync(fd);
    Ops().Close(fd);
    CheckRc(err, "fsync directory");
}

void WriteZerosAndSync(const TString& path, ui64 size) {
    int fd = -1;
    CheckRc(Ops().Open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600, fd), "create " + path);
    CheckRc(Ops().Fallocate(fd, size), "fallocate " + path);
    TVector<char> zeros(1 << 20, 0);
    for (ui64 off = 0; off < size; ) {
        size_t n = Min<ui64>(zeros.size(), size - off);
        CheckRc(Ops().Pwrite(fd, zeros.data(), n, off), "write " + path);
        off += n;
    }
    CheckRc(Ops().Fsync(fd), "fsync " + path);
    Ops().Close(fd);
}

void CheckFilesystem(const TString& path) {
    struct statfs fs;
    if (statfs(path.c_str(), &fs) != 0) {
        ythrow yexception() << "cannot stat filesystem for " << path.Quote();
    }
    constexpr ui64 EXT4 = 0xEF53;
    constexpr ui64 XFS = 0x58465342;
    if (fs.f_type != EXT4 && fs.f_type != XFS) {
        ythrow yexception() << "FileSet supports only ext4 and XFS, path# " << path.Quote();
    }
}

} // namespace

bool IsFileSetDirectory(const TString& path) {
    return IsFileSetPath(path);
}

ui64 FileSetDiskSizeBytes(const TString& path) {
    struct stat st;
    if (Ops().Stat(path + "/unformatted", st) == 0) {
        return st.st_size;
    }
    if (Ops().Stat(path + "/system", st) == 0) {
        return 8ull << 30;
    }
    return 0;
}

void ObliterateFileSet(const TString& path, ui64 metadataSize) {
    CheckFilesystem(path);
    TFsPath dir(path);
    if (!dir.Exists() || !dir.IsDirectory()) {
        ythrow yexception() << "FileSet path is not a directory: " << path.Quote();
    }

    int dirFd = -1;
    CheckRc(Ops().Open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, dirFd), "open FileSet");
    if (int err = Ops().Flock(dirFd, LOCK_EX | LOCK_NB)) {
        Ops().Close(dirFd);
        ythrow yexception() << "FileSet directory is locked, errno# " << err;
    }

    TString systemPath = path + "/system";
    struct stat st;
    if (Ops().Stat(systemPath, st) == 0) {
        int fd = -1;
        CheckRc(Ops().Open(systemPath, O_RDWR | O_CLOEXEC, 0, fd), "open system");
        TVector<char> zeros(96 * 1024, 0);
        CheckRc(Ops().Pwrite(fd, zeros.data(), zeros.size(), 0), "wipe format");
        CheckRc(Ops().Fsync(fd), "fsync system");
        Ops().Close(fd);
    }

    auto removeIfPresent = [&](const TString& name) {
        TString file = path + "/" + name;
        if (Ops().Stat(file, st) == 0) {
            CheckRc(Ops().Unlink(file), "unlink " + name);
        }
    };
    removeIfPresent("log");
    removeIfPresent("metadata");
    removeIfPresent("unformatted.new");

    TString dataDir = path + "/data";
    TVector<TString> names;
    if (Ops().Stat(dataDir, st) == 0) {
        Ops().Listdir(dataDir, names);
        for (const auto& name : names) {
            CheckRc(Ops().Unlink(dataDir + "/" + name), "unlink chunk");
        }
        SyncPath(dataDir);
    } else {
        CheckRc(Ops().Mkdir(dataDir, 0700), "mkdir data");
    }
    removeIfPresent("system");

    ui64 unformattedSize = 96 * 1024 + metadataSize;
    WriteZerosAndSync(path + "/unformatted.new", unformattedSize);
    CheckRc(Ops().Rename(path + "/unformatted.new", path + "/unformatted"), "rename unformatted");
    SyncPath(dataDir);
    SyncPath(path);
    Ops().Close(dirFd);
}

void PrepareFileSetForFormat(const TString& path, ui64 logicalSize, ui32 chunkSize, ui32 expectedSlots,
    ui32 metadataChunks, TFileSetGeometry& geometry)
{
    CheckFilesystem(path);
    struct stat st;
    if (Ops().Stat(path + "/unformatted", st) != 0) {
        ythrow yexception() << "FileSet directory is not prepared: " << path.Quote();
    }

    ui32 totalChunks = logicalSize / chunkSize;
    TDiskFormat probe = {};
    probe.ChunkSize = chunkSize;
    probe.SectorSize = DefaultSectorSize;
    probe.SysLogSectorCount = RecordsInSysLog * probe.SysLogSectorsPerRecord();
    ui64 firstSectorIdx = probe.FirstSysLogSectorIdx();
    ui64 endSectorIdx = firstSectorIdx + probe.SysLogSectorCount * ReplicationFactor;
    ui32 systemChunks = (endSectorIdx * probe.SectorSize + chunkSize - 1) / chunkSize;
    ui32 logChunks = DefaultFileSetLogChunks(expectedSlots ? expectedSlots : 2);

    geometry.ChunkSize = chunkSize;
    geometry.SystemChunks = systemChunks;
    geometry.LogChunks = logChunks;
    geometry.MetadataChunks = metadataChunks;
    geometry.TotalChunks = totalChunks;
    geometry.SystemFileSize = ui64(systemChunks) * chunkSize;

    auto removeIfPresent = [&](const TString& name) {
        TString file = path + "/" + name;
        if (Ops().Stat(file, st) == 0) {
            CheckRc(Ops().Unlink(file), "unlink leftover " + name);
        }
    };
    removeIfPresent("system");
    removeIfPresent("metadata");
    removeIfPresent("log");
    TString dataDir = path + "/data";
    TVector<TString> names;
    if (Ops().Stat(dataDir, st) == 0) {
        Ops().Listdir(dataDir, names);
        for (const auto& name : names) {
            CheckRc(Ops().Unlink(dataDir + "/" + name), "unlink leftover chunk");
        }
    } else {
        CheckRc(Ops().Mkdir(dataDir, 0700), "mkdir data");
    }

    WriteZerosAndSync(path + "/system", geometry.SystemFileSize);
    WriteZerosAndSync(path + "/metadata", ui64(metadataChunks) * chunkSize);
    WriteZerosAndSync(path + "/log", ui64(logChunks) * chunkSize);

    // Phase 1: create every user chunk in advance so the I/O path can use today's semantics.
    ui32 dataBegin = systemChunks + logChunks + metadataChunks;
    for (ui32 idx = dataBegin; idx < totalChunks; ++idx) {
        TString chunkPath = dataDir + "/" + FileSetChunkName(idx);
        int fd = -1;
        CheckRc(Ops().Open(chunkPath, O_RDWR | O_CREAT | O_CLOEXEC, 0600, fd), "create chunk");
        CheckRc(Ops().Fallocate(fd, chunkSize), "fallocate chunk");
        CheckRc(Ops().Fsync(fd), "fsync chunk");
        Ops().Close(fd);
    }
    SyncPath(dataDir);
    SyncPath(path);
}

bool ReadFileSetLayout(const ui8* formatSector, TFileSetLayout& layout) {
    memcpy(&layout, formatSector + FileSetLayoutOffset, sizeof(layout));
    return layout.IsValid();
}

void WriteFileSetLayout(ui8* formatSector, const TFileSetLayout& layout) {
    memcpy(formatSector + FileSetLayoutOffset, &layout, sizeof(layout));
}

} // namespace NKikimr

#include "blobstorage_pdisk_ut_env.h"
#include "blobstorage_pdisk_fileset.h"
#include "blobstorage_pdisk_fileset_broker.h"
#include "blobstorage_pdisk_fileset_format.h"
#include "blobstorage_pdisk_fileset_pool.h"
#include "blobstorage_pdisk_tools.h"

#include <library/cpp/testing/unittest/registar.h>

#include <util/folder/path.h>
#include <util/system/file.h>
#include <util/system/fs.h>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace NKikimr {

namespace {

TActorTestContext::TSettings FileSetSettings() {
    TActorTestContext::TSettings settings;
    settings.UseSectorMap = false;
    settings.UseFileSet = true;
    settings.ChunkSize = 32u << 20;
    settings.PhysicalChunkSize = 32u << 20;
    // S + L + M + 64 chunks at 32 MiB, rounded up.
    settings.DiskSize = 3ull << 30;
    settings.SmallDisk = true;
    return settings;
}

} // namespace

Y_UNIT_TEST_SUITE(TPDiskFileSet) {
    Y_UNIT_TEST(FormatAndStart) {
        TActorTestContext context(FileSetSettings());
        UNIT_ASSERT(TFsPath(context.TestCtx.Path).IsDirectory());
        UNIT_ASSERT(NFs::Exists(context.TestCtx.Path + "/system"));
        UNIT_ASSERT(NFs::Exists(context.TestCtx.Path + "/metadata"));
        UNIT_ASSERT(NFs::Exists(context.TestCtx.Path + "/log"));
        UNIT_ASSERT(NFs::Exists(context.TestCtx.Path + "/data"));
        UNIT_ASSERT(!NFs::Exists(context.TestCtx.Path + "/unformatted"));

        auto* pdisk = context.GetPDisk();
        UNIT_ASSERT(pdisk);
        UNIT_ASSERT(NPDisk::IsFileSetFormat(pdisk->Format));
        UNIT_ASSERT(pdisk->BlockDevice);
        UNIT_ASSERT(pdisk->BlockDevice->GetFileSetControl());
        const auto& geometry = pdisk->BlockDevice->GetFileSetControl()->GetGeometry();
        UNIT_ASSERT(geometry.SystemChunks >= 1);
        UNIT_ASSERT(geometry.LogChunks >= 8);
        UNIT_ASSERT_VALUES_EQUAL(geometry.MetadataChunks, 1u);
        UNIT_ASSERT(geometry.TotalChunks >= geometry.SystemChunks + geometry.LogChunks + geometry.MetadataChunks + 64);

        ui32 readyFiles = 0;
        TVector<TString> names;
        TFsPath(context.TestCtx.Path + "/data").ListNames(names);
        readyFiles = names.size();
        UNIT_ASSERT(readyFiles >= 12);
        UNIT_ASSERT(readyFiles <= 16);
    }

    Y_UNIT_TEST(FormatInfoReadsLayout) {
        TActorTestContext context(FileSetSettings());
        TPDiskInfo info;
        NPDisk::TMainKey mainKey{.Keys = {NPDisk::YdbDefaultPDiskSequence}, .IsInitialized = true};
        UNIT_ASSERT(ReadPDiskFormatInfo(context.TestCtx.Path, mainKey, info, false));
        UNIT_ASSERT(info.FormatFlags.Contains("FormatFlagFileSet"));
        UNIT_ASSERT_VALUES_EQUAL(info.DiskGuid, context.TestCtx.PDiskGuid);
        UNIT_ASSERT_VALUES_EQUAL(info.RawChunkSizeBytes, 32u << 20);
    }

    Y_UNIT_TEST(TruncatedSystemRefusesFormatInfo) {
        TActorTestContext context(FileSetSettings());
        TString systemPath = context.TestCtx.Path + "/system";
        UNIT_ASSERT(NFs::Exists(systemPath));
        TFile file(systemPath, OpenExisting | RdWr);
        file.Resize(4096);
        file.Close();

        TPDiskInfo info;
        NPDisk::TMainKey mainKey{.Keys = {NPDisk::YdbDefaultPDiskSequence}, .IsInitialized = true};
        UNIT_ASSERT(!ReadPDiskFormatInfo(context.TestCtx.Path, mainKey, info, false));
    }

    Y_UNIT_TEST(ObliterateLeavesReadableUnformatted) {
        TTempDir dir;
        TString path = dir.Name() + "/fileset";
        MakeDirIfNotExist(path.c_str(), 0700);
        ObliterateFileSet(path);
        UNIT_ASSERT(NFs::Exists(path + "/unformatted"));
        UNIT_ASSERT(!NFs::Exists(path + "/system"));
        ObliterateDisk(path);
        UNIT_ASSERT(NFs::Exists(path + "/unformatted"));
    }

    Y_UNIT_TEST(DirectoryLockHeldWhileRunning) {
        TActorTestContext context(FileSetSettings());
        UNIT_ASSERT(context.GetPDisk());
        int fd = ::open(context.TestCtx.Path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        UNIT_ASSERT(fd >= 0);
        UNIT_ASSERT(::flock(fd, LOCK_EX | LOCK_NB) != 0);
        ::close(fd);
    }

    Y_UNIT_TEST(BrokerNeverPromisesMoreThanFreeSpace) {
        UNIT_ASSERT_VALUES_EQUAL(TFilesystemSpaceBroker::Sub(5, 8), 0u);
        UNIT_ASSERT_VALUES_EQUAL(TFilesystemSpaceBroker::Sub(8, 5), 3u);

        TFilesystemSpaceBroker broker;
        broker.Register(1, ".", 32u << 20, 64u << 20, 0, 1);
        broker.Register(2, ".", 16u << 20, 32u << 20, 0, 1);
        broker.UpdateUsage(1, 1, 2, 0, 20, 0);
        broker.UpdateUsage(2, 1, 2, 0, 20, 0);
        auto g1 = broker.GetGrant(1);
        auto g2 = broker.GetGrant(2);
        UNIT_ASSERT(g1.Growth + 3 <= 23);
        UNIT_ASSERT(g2.Growth + 3 <= 23);
    }

    Y_UNIT_TEST(PoolDampingMovesOnlyOnTwoStepsUp) {
        UNIT_ASSERT_VALUES_EQUAL(FileSetPoolStep(100), 2u);
        UNIT_ASSERT_VALUES_EQUAL(DampFileSetPool(100, 101, 10), 100u);
        UNIT_ASSERT_VALUES_EQUAL(DampFileSetPool(100, 99, 10), 98u);
        UNIT_ASSERT_VALUES_EQUAL(DampFileSetPool(100, 104, 10), 104u);
        UNIT_ASSERT_VALUES_EQUAL(DampFileSetPool(50, 10, 12), 12u);
    }

    Y_UNIT_TEST(WhiteboardReportsEffectivePool) {
        TActorTestContext context(FileSetSettings());
        auto* pdisk = context.GetPDisk();
        UNIT_ASSERT(pdisk);
        auto* report = NActors::NewEvent<NPDisk::TEvWhiteboardReportResult>();
        report->PDiskState = std::make_unique<NNodeWhiteboard::TEvWhiteboard::TEvPDiskStateUpdate>();
        auto request = std::unique_ptr<NPDisk::TWhiteboardReport>(
            pdisk->ReqCreator.CreateFromArgs<NPDisk::TWhiteboardReport>(context.Sender, report));
        pdisk->WhiteboardReport(*request);
        const auto result = context.GetRuntime()->GrabEdgeEvent<NPDisk::TEvWhiteboardReportResult>(context.Sender);
        UNIT_ASSERT(result);
        UNIT_ASSERT(result->Get()->PDiskState->Record.GetTotalSize() < pdisk->Format.DiskSize);
        UNIT_ASSERT(result->Get()->PDiskState->Record.GetAvailableSize() > 0);
    }
}

} // namespace NKikimr

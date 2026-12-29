#include "blobstorage_pdisk_ut_env.h"
#include "blobstorage_pdisk_fileset.h"
#include "blobstorage_pdisk_fileset_format.h"
#include "blobstorage_pdisk_tools.h"

#include <library/cpp/testing/unittest/registar.h>

#include <util/folder/path.h>
#include <util/system/file.h>
#include <util/system/fs.h>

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
}

} // namespace NKikimr

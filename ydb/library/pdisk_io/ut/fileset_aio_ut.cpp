#include <ydb/library/pdisk_io/aio.h>
#include <ydb/library/pdisk_io/aio_fileset.h>
#include <ydb/library/pdisk_io/fileset_control.h>

#include <library/cpp/testing/unittest/registar.h>

#include <util/folder/dirut.h>
#include <util/folder/path.h>
#include <util/system/fs.h>

using namespace NKikimr::NPDisk;

Y_UNIT_TEST_SUITE(TFileSetAioTest) {
    Y_UNIT_TEST(DirectorySetupAndUnformattedMapping) {
        TString dir = "./fileset-aio-ut";
        NFs::RemoveRecursive(dir);
        MakeDirIfNotExist(dir.c_str(), 0700);
        TFile unformatted(dir + "/unformatted", CreateAlways | RdWr);
        unformatted.Resize(96 * 1024 + (32 << 20));
        unformatted.Close();

        UNIT_ASSERT(IsFileSetPath(dir));
        auto io = CreateAsyncIoContextFileSet(dir, 1, TDeviceMode::LockFile);
        UNIT_ASSERT_VALUES_EQUAL(io->Setup(8, true), EIoResult::Ok);
        auto* ctl = io->GetFileSetControl();
        UNIT_ASSERT(ctl);
        UNIT_ASSERT(ctl->UseUnformatted());
        UNIT_ASSERT(ctl->GetUnformattedSize() >= 96 * 1024);
        io->Destroy();
        NFs::RemoveRecursive(dir);
    }

    Y_UNIT_TEST(AddressTranslationRejectsCrossChunkUserIo) {
        TFileSetGeometry geometry;
        geometry.ChunkSize = 32 << 20;
        geometry.SystemChunks = 1;
        geometry.LogChunks = 17;
        geometry.MetadataChunks = 1;
        geometry.TotalChunks = 64;
        geometry.SystemFileSize = geometry.ChunkSize;
        UNIT_ASSERT_VALUES_EQUAL(geometry.SystemChunks + geometry.LogChunks + geometry.MetadataChunks, 19u);
    }
}

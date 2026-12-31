#include "blobstorage_pdisk_ut_context.h"
#include "blobstorage_pdisk_ut_helpers.h"

#include <util/folder/dirut.h>

namespace NKikimr {

TTestContext::TTestContext(bool useSectorMap, EDiskMode diskMode, ui64 diskSize, const TString& usePath, bool useFileSet) {

    if (useSectorMap) {
        const auto compression = NPDisk::NSectorMap::TryGetCompressionFromPath(usePath);
        Y_ABORT_UNLESS(compression, "Invalid SectorMap compression in path: %s", usePath.c_str());
        SectorMap = new NPDisk::TSectorMap(diskSize, diskMode, *compression);
    } else {
        if (usePath) {
            Path = usePath;
            Cerr << "Using specified Path# " << Path << Endl;
        } else {
            TempDir.Reset(new TTempDir);
            if (useFileSet) {
                Path = TString(GetDir()) + "/fileset";
                MakeDirIfNotExist(Path.c_str(), 0700);
                Cerr << "FileSet Path# " << Path << Endl;
            } else {
                Path = CreateFile(GetDir(), diskSize);
                Cerr << "Path# " << Path << Endl;
            }
        }
    }
}

} // namespace NKikimr

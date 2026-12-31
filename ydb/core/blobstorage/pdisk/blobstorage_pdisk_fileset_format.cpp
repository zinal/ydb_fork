#include "blobstorage_pdisk_fileset_format.h"

#include <util/string/printf.h>

namespace NKikimr::NPDisk {

TString FileSetChunkName(ui32 chunkIdx) {
    return Sprintf("%08x", chunkIdx);
}

ui32 DefaultFileSetLogChunks(ui32 expectedSlots) {
    if (expectedSlots <= 3) {
        return 17;
    }
    if (expectedSlots == 4) {
        return 18;
    }
    if (expectedSlots <= 8) {
        return 24;
    }
    return 44;
}

ui64 FileSetSystemFileSize(const TDiskFormat& format) {
    ui64 bytes = ui64(format.SystemChunkCount) * format.ChunkSize;
    return AlignUp(bytes, ui64(4096));
}

} // namespace NKikimr::NPDisk

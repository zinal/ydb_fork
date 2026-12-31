#pragma once

#include "blobstorage_pdisk_fileset_format.h"
#include "blobstorage_pdisk_tools.h"

#include <ydb/library/pdisk_io/fileset_control.h>

namespace NKikimr {

bool IsFileSetDirectory(const TString& path);
void ObliterateFileSet(const TString& path, ui64 metadataSize = 32ull << 20);
void PrepareFileSetForFormat(const TString& path, ui64 logicalSize, ui32 chunkSize, ui32 expectedSlots,
    ui32 metadataChunks, NPDisk::TFileSetGeometry& geometry);
bool ReadFileSetLayout(const ui8* formatSector, NPDisk::TFileSetLayout& layout);
void WriteFileSetLayout(ui8* formatSector, const NPDisk::TFileSetLayout& layout);
ui64 FileSetDiskSizeBytes(const TString& path);

} // namespace NKikimr

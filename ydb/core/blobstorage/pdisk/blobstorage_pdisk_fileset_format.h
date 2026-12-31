#pragma once

#include "blobstorage_pdisk_crypto.h"
#include "blobstorage_pdisk_data.h"

namespace NKikimr::NPDisk {

constexpr ui64 MagicFileSetLayout = 0xF11E5E7A10C0FFEEULL;
constexpr ui32 FileSetLayoutOffset = 4096;
constexpr ui32 FileSetFormatFlag = 1u << 9;

#pragma pack(push, 1)
struct TFileSetLayout {
    ui64 Magic;
    ui32 Version;
    ui32 Size;
    ui32 SystemChunks;
    ui32 LogChunks;
    ui32 MetadataChunks;
    ui32 Reserved0;
    ui64 SystemFileSize;
    ui64 Reserved1[8];
    THash Hash;

    TFileSetLayout() {
        Clear();
    }

    void Clear() {
        memset(this, 0, sizeof(*this));
        Magic = MagicFileSetLayout;
        Version = 1;
        Size = sizeof(TFileSetLayout);
    }

    void SetHash() {
        TPDiskHashCalculator hasher;
        hasher.Hash(this, offsetof(TFileSetLayout, Hash));
        Hash = hasher.GetHashResult();
    }

    bool IsValid() const {
        if (Magic != MagicFileSetLayout || Version != 1 || Size != sizeof(TFileSetLayout)) {
            return false;
        }
        TPDiskHashCalculator hasher;
        hasher.Hash(this, offsetof(TFileSetLayout, Hash));
        return Hash == hasher.GetHashResult();
    }
};
#pragma pack(pop)

static_assert(sizeof(TFileSetLayout) == 112, "TFileSetLayout must stay 112 bytes");
static_assert(FileSetLayoutOffset + sizeof(TFileSetLayout) < FormatSectorSize - sizeof(TDataSectorFooter),
    "layout record must fit into a format sector");

inline bool IsFileSetFormat(const TDiskFormat& format) {
    return format.FormatFlags & FileSetFormatFlag;
}

TString FileSetChunkName(ui32 chunkIdx);
ui32 DefaultFileSetLogChunks(ui32 expectedSlots);
ui64 FileSetSystemFileSize(const TDiskFormat& format);

} // namespace NKikimr::NPDisk

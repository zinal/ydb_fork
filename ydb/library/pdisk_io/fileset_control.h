#pragma once

#include <util/generic/string.h>
#include <util/system/file.h>

#include <functional>

namespace NKikimr::NPDisk {

struct TFileSetGeometry {
    ui32 ChunkSize = 0;
    ui32 SystemChunks = 0;
    ui32 LogChunks = 0;
    ui32 MetadataChunks = 0;
    ui32 TotalChunks = 0;
    ui64 SystemFileSize = 0;
};

class IFileSetControl {
public:
    virtual ~IFileSetControl() = default;

    virtual bool UseUnformatted() = 0;
    virtual ui64 GetUnformattedSize() const = 0;
    virtual int CreateFixedFiles(const TFileSetGeometry& geometry) = 0;
    virtual int RemoveUnformatted() = 0;
    virtual void SetLayout(const TFileSetGeometry& geometry) = 0;
    virtual const TFileSetGeometry& GetGeometry() const = 0;
    virtual TString ValidateLayout(const TFileSetGeometry& geometry) = 0;
    virtual void AttachChunk(ui32 chunkIdx, TFileHandle fd) = 0;
    virtual void DetachChunk(ui32 chunkIdx, std::function<void()> onClosed) = 0;
    virtual bool PinChunk(ui32 chunkIdx) = 0;
    virtual void UnpinChunk(ui32 chunkIdx) = 0;
    virtual int OpenChunk(ui32 chunkIdx) = 0;
    virtual TString GetErrorReason() const = 0;
    virtual bool IsFileSet() const {
        return true;
    }
};

} // namespace NKikimr::NPDisk

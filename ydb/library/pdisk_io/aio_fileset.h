#pragma once

#include "aio.h"
#include "fileset_control.h"

namespace NKikimr::NPDisk {

std::unique_ptr<IAsyncIoContext> CreateAsyncIoContextFileSet(const TString& path, ui32 pDiskId, TDeviceMode::TFlags flags);
bool IsFileSetPath(const TString& path);

} // namespace NKikimr::NPDisk

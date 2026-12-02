#ifndef CROFFICE_ENGINE_METAFILE_H_
#define CROFFICE_ENGINE_METAFILE_H_

#include "base/containers/span.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "ui/gfx/geometry/size.h"

namespace croffice {

// Replays the polygon drawing subset of MS-WMF and MS-EMF. Unsupported
// drawing operations reject the entire picture to avoid partial artwork.
SkBitmap DecodeMetafile(base::span<const uint8_t> bytes, gfx::Size size);

}  // namespace croffice

#endif

// libFuzzer: lector de orientación EXIF (bloques TIFF de JPEG, PNG eXIf y WebP).
#include "decode/Exif.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    ExifOrientation({data, size});
    ExifOrientationWithHeader({data, size});
    return 0;
}

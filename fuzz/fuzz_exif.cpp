// libFuzzer: lector EXIF (orientación y datos de captura para el panel de información) e índice MPF.
#include "decode/Exif.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    ExifOrientation({data, size});
    ExifOrientationWithHeader({data, size});
    ExifSummary summary;
    ParseExif({data, size}, summary);
    ExifSummary found;
    FindExif({data, size}, found);
    MpfImages({data, size});
    return 0;
}

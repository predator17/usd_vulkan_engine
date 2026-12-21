// Single translation unit compiling third-party stb_image, stb_image_write, and tinyexr
// implementations (analogous to src/render/vma_impl.cpp).

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#define TINYEXR_USE_MINIZ 1
#define TINYEXR_IMPLEMENTATION
#include <tinyexr.h>

// image_flip.h - the one place that keeps the "flip vertically on load" flags
// of the two image decoders AAE links (png_loader and jpeg_loader) in step.
//
// Both flags are process-wide. Textures are PNG, the frontend preview may be
// PNG or JPG, and the preview's orientation has always followed the same
// process-wide flag as every other load. Setting both decoders here keeps every
// load's orientation identical whichever decoder handles the file.
#ifndef AAE_IMAGE_FLIP_H
#define AAE_IMAGE_FLIP_H

#include "png_loader.h"
#include "jpeg_loader.h"

inline void image_set_flip_vertically_on_load(int flip)
{
	png_loader::set_flip_vertically_on_load(flip);
	jpeg_loader::set_flip_vertically_on_load(flip);
}

#endif // AAE_IMAGE_FLIP_H

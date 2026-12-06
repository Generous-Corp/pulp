// PNG to tightly packed sRGB RGBA through ImageIO, for the keyboard paint-path
// test. Kept in its own file: the system image headers declare a global Rect.

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include <cstddef>
#include <cstdint>
#include <vector>

bool pulp_test_decode_png_rgba(const std::vector<std::uint8_t>& png,
                               std::vector<std::uint8_t>& rgba, std::size_t& width,
                               std::size_t& height) {
    if (png.empty())
        return false;
    CFDataRef data = CFDataCreate(nullptr, png.data(), static_cast<CFIndex>(png.size()));
    CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
    CFRelease(data);
    if (!source)
        return false;
    CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    CFRelease(source);
    if (!image)
        return false;
    width = CGImageGetWidth(image);
    height = CGImageGetHeight(image);
    rgba.assign(width * height * 4, 0);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context =
        CGBitmapContextCreate(rgba.data(), width, height, 8, width * 4, space,
                              kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (context) {
        CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
        CGContextRelease(context);
    }
    CGImageRelease(image);
    return context != nullptr;
}

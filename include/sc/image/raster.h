#pragma once
#include <sc/core/color.h>
#include <sc/geometry/line.h>
#include <sc/geometry/point.h>
#include <sc/geometry/rect.h>
#include <sc/geometry/size.h>
#include <sc/graphics/paint.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace sc::image {
    /// An image file's format, as read and written by sc::image::raster.
    enum class format { png, jpeg, gif, webp, bmp, tiff };

    /// "PNG", "JPEG", "GIF", "WEBP", "BMP" or "TIFF".
    [[nodiscard]] std::string_view name_of(format type);

    /// "image/png", "image/jpeg" and so on.
    [[nodiscard]] std::string_view mime_type_of(format type);

    /// The format a file name's extension names (.png, .jpg/.jpeg, .gif, .webp, .bmp, .tif/.tiff, in
    /// any case); nullopt for another one.
    [[nodiscard]] std::optional<format> format_of(const std::filesystem::path &file);

    /// A colour written as text: CSS as sc::color reads it (#rgb, #rrggbb, rgb(), rgba(), hsl(),
    /// hsla(), a CSS colour name, "transparent"), plus #rgba and #rrggbbaa. Throws
    /// std::invalid_argument for text that is none of these (sc::color would make it black).
    [[nodiscard]] color color_of(std::string_view text);

    /// An image with an alpha channel, eight bits a channel, for editing: logos trimmed, framed,
    /// scaled, placed on a canvas and written out again. Read from JPEG (turned upright by its EXIF
    /// orientation), PNG, GIF, WebP, BMP and TIFF (their first frame or page); written as PNG, JPEG,
    /// WebP, BMP or TIFF, never with the source's metadata (EXIF, ICC profiles, comments). Edits
    /// change it in place; copies are independent.
    ///
    /// Colours compare by how far apart they are, a fuzz from 0 (exactly the same) to 1, as
    /// ImageMagick measures it: sqrt(da² + a1·a2·(dr² + dg² + db²) / 3) with every channel from 0
    /// to 1, so black to white is 1 and two fully transparent colours are the same. ImageMagick's
    /// fuzz on its 0..65535 scale is fuzz / 65535 here (1000 is 0.015).
    class raster {
    public:
        /// An empty image, 0x0.
        raster();

        /// A blank image of this size, filled with colour (which may be transparent).
        raster(size_i size, const color &colour);

        raster(const raster &copy_from);
        raster(raster &&move_from) noexcept;
        raster &operator=(const raster &copy_from);
        raster &operator=(raster &&move_from) noexcept;
        ~raster();

        /// Reads an image file; throws std::runtime_error when it isn't one it reads.
        [[nodiscard]] static raster open(const std::filesystem::path &file);

        /// Reads an image file's bytes, the same.
        [[nodiscard]] static raster decode(std::string_view bytes);

        /// A vertical gradient: from at the top row to to at the bottom one, mixed with their alpha
        /// premultiplied, so transparent to white fades in white (not through grey).
        [[nodiscard]] static raster gradient(size_i size, const color &from, const color &to);

        [[nodiscard]] size_i size() const;

        [[nodiscard]] bool empty() const;

        /// The format it was read in; output() and encoded() write it in this one. PNG for a blank
        /// image or a gradient, and for a GIF (which it doesn't write).
        [[nodiscard]] image::format format() const;

        /// Sets the format output() writes; GIF throws std::invalid_argument.
        void format(image::format type);

        /// The pixel at point, transparent outside the image.
        [[nodiscard]] color pixel(point_i at) const;

        /// Sets the pixel at point to colour (not blended); nothing outside the image.
        void pixel(point_i at, const color &colour);

        /// Cuts off the edges that match the corners (the top left for the left and top edges, the
        /// top right for the right edge, the bottom left for the bottom one) within fuzz, as
        /// ImageMagick's trim does. An image that is all one colour stays as it is.
        void trim(double fuzz = 0);

        /// Frames the image in colour: width.width() columns on the left and right, width.height()
        /// rows on the top and bottom.
        void border(const color &colour, size_i width);

        /// Scales to new_size; a width or height of 0 follows from the other, keeping the aspect
        /// ratio (not both). Smaller by area averaging, larger by Lanczos, with the alpha
        /// premultiplied so transparent pixels don't bleed their colour into the edges. Throws
        /// std::invalid_argument for 0x0.
        void resize(size_i new_size);

        /// Keeps only area; the part of it outside the image is left out. An area that misses the
        /// image entirely throws std::invalid_argument.
        void crop(const rect_i &area);

        /// A canvas of new_size filled with background, with the image's top left corner at at
        /// (which may be negative, or past the canvas: what falls outside is cut off).
        void extent(size_i new_size, point_i at, const color &background);

        /// Lays over on top, its top left corner at at, blended by its alpha (source over).
        void composite(const raster &over, point_i at);

        /// Makes the pixels within fuzz of colour transparent (their colour kept).
        void transparent(const color &colour, double fuzz = 0);

        /// Multiplies every pixel's alpha by factor, from 0 (invisible) to 1 (as it is).
        void opacity(double factor);

        /// Mirrors top to bottom.
        void flip();

        /// Mirrors left to right.
        void flop();

        /// Turns clockwise by degrees (negative: anticlockwise). The canvas grows to hold the whole
        /// turned image, its new corners filled with background; a multiple of 90 is exact.
        void rotate(double degrees, const color &background);

        /// Draws a line in the stroke's colour and width, antialiased and blended by its alpha.
        void draw(const line &shape, const graphics::stroke &stroke);

        /// The image as a file's bytes in type. quality is 1 to 100 for JPEG and WebP (100 is
        /// lossless WebP) and ignored by the others. JPEG and BMP have no alpha: the image is laid
        /// on white for them. GIF throws std::invalid_argument; std::runtime_error when encoding fails.
        [[nodiscard]] std::string encoded(image::format type, int quality = 90) const;

        /// The same in format().
        [[nodiscard]] std::string encoded(int quality = 90) const;

        /// Writes the file in the format its extension names (std::invalid_argument for an
        /// extension it doesn't write); std::runtime_error when it can't.
        void save(const std::filesystem::path &file, int quality = 90) const;

    private:
        struct internals;
        std::unique_ptr<internals> impl;
    };
}

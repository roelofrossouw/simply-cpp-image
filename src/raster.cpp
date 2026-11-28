#include <sc/image/raster.h>

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <gif_lib.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

// Pixels are 8-bit BGRA (OpenCV's order), alpha straight (not premultiplied); resizing and turning
// premultiply for the while they mix neighbours.
namespace sc::image {
    struct raster::internals {
        cv::Mat mat; // CV_8UC4
        image::format type = image::format::png;
    };

    namespace {
        cv::Vec4b bgra_of(const color &colour) {
            const auto channel = [](const double value) { return static_cast<uchar>(std::lround(std::clamp(value, 0.0, 1.0) * 255)); };
            return {channel(colour.blue()), channel(colour.green()), channel(colour.red()), channel(colour.alpha())};
        }

        cv::Scalar scalar_of(const color &colour) {
            const auto bgra = bgra_of(colour);
            return {double(bgra[0]), double(bgra[1]), double(bgra[2]), double(bgra[3])};
        }

        color color_of_pixel(const cv::Vec4b &bgra) { return {bgra[2] / 255.0, bgra[1] / 255.0, bgra[0] / 255.0, bgra[3] / 255.0}; }

        // ImageMagick's colour distance (IsMagickColorSimilar), every channel 0 to 1: alpha's
        // difference, then red, green and blue's weighed by both alphas, a third each.
        class similar {
        public:
            similar(const cv::Vec4b &target, const double fuzz) : target_(target), limit_(fuzz * fuzz + 1e-12) {
                if (!(fuzz >= 0 && fuzz <= 1)) throw std::invalid_argument{"sc::image::raster: the fuzz is from 0 to 1"};
            }

            bool operator()(const cv::Vec4b &pixel) const {
                const double a1 = pixel[3] / 255.0, a2 = target_[3] / 255.0;
                double distance = (a1 - a2) * (a1 - a2);
                if (distance > limit_) return false;
                const double scale = a1 * a2;
                if (scale <= 1e-12) return true;
                for (int c = 0; c < 3; ++c) {
                    const double d = (pixel[c] - target_[c]) / 255.0;
                    distance += scale * d * d / 3;
                }
                return distance <= limit_;
            }

        private:
            cv::Vec4b target_;
            double limit_;
        };

        bool opaque(const cv::Mat &bgra) {
            for (int y = 0; y < bgra.rows; ++y) {
                const auto *row = bgra.ptr<cv::Vec4b>(y);
                for (int x = 0; x < bgra.cols; ++x)
                    if (row[x][3] != 255) return false;
            }
            return true;
        }

        // Float BGRA with the colour multiplied by alpha (0..255 each), and back.
        cv::Mat premultiplied(const cv::Mat &bgra) {
            cv::Mat out;
            bgra.convertTo(out, CV_32FC4);
            for (int y = 0; y < out.rows; ++y) {
                auto *row = out.ptr<cv::Vec4f>(y);
                for (int x = 0; x < out.cols; ++x) {
                    const float a = row[x][3] / 255.0f;
                    row[x][0] *= a, row[x][1] *= a, row[x][2] *= a;
                }
            }
            return out;
        }

        cv::Mat straight(const cv::Mat &premultiplied) {
            cv::Mat in = premultiplied, out(premultiplied.size(), CV_8UC4);
            for (int y = 0; y < in.rows; ++y) {
                const auto *from = in.ptr<cv::Vec4f>(y);
                auto *to = out.ptr<cv::Vec4b>(y);
                for (int x = 0; x < in.cols; ++x) {
                    const float a = std::clamp(from[x][3], 0.0f, 255.0f);
                    for (int c = 0; c < 3; ++c) to[x][c] = a > 0 ? cv::saturate_cast<uchar>(from[x][c] * 255.0f / a) : 0;
                    to[x][3] = cv::saturate_cast<uchar>(a);
                }
            }
            return out;
        }

        // Source over: over laid on base, its top left at at; what falls outside base is cut off.
        void blend(cv::Mat &base, const cv::Mat &over, const cv::Point at, const cv::Mat *coverage = nullptr) {
            const cv::Rect target = cv::Rect{at, over.size()} & cv::Rect{0, 0, base.cols, base.rows};
            for (int y = target.y; y < target.y + target.height; ++y) {
                auto *to = base.ptr<cv::Vec4b>(y);
                const auto *from = over.ptr<cv::Vec4b>(y - at.y);
                const uchar *cover = coverage ? coverage->ptr<uchar>(y - at.y) : nullptr;
                for (int x = target.x; x < target.x + target.width; ++x) {
                    const auto &s = from[x - at.x];
                    double sa = s[3] / 255.0;
                    if (cover) sa *= cover[x - at.x] / 255.0;
                    if (sa <= 0) continue;
                    auto &d = to[x];
                    const double da = d[3] / 255.0;
                    const double oa = sa + da * (1 - sa);
                    for (int c = 0; c < 3; ++c) d[c] = cv::saturate_cast<uchar>((s[c] * sa + d[c] * da * (1 - sa)) / oa);
                    d[3] = cv::saturate_cast<uchar>(oa * 255);
                }
            }
        }

        cv::Mat to_bgra(const cv::Mat &read) {
            cv::Mat eight = read;
            if (read.depth() == CV_16U) read.convertTo(eight, CV_8U, 1.0 / 257);
            else if (read.depth() == CV_32F || read.depth() == CV_64F) read.convertTo(eight, CV_8U, 255);
            else if (read.depth() != CV_8U) read.convertTo(eight, CV_8U);
            cv::Mat out;
            switch (eight.channels()) {
                case 1: cv::cvtColor(eight, out, cv::COLOR_GRAY2BGRA); break;
                case 3: cv::cvtColor(eight, out, cv::COLOR_BGR2BGRA); break;
                case 4: out = eight; break;
                default: throw std::runtime_error{"sc::image::raster: an image with " + std::to_string(eight.channels()) + " channels"};
            }
            return out;
        }

        // GIF by giflib (OpenCV reads it only from 4.11): the first frame on the logical screen,
        // transparent where it has no pixels or its transparent colour.
        cv::Mat decode_gif(const std::string_view bytes) {
            struct source {
                std::string_view bytes;
                size_t at = 0;
            } input{bytes};
            const InputFunc reader = [](GifFileType *gif, GifByteType *buffer, const int wanted) -> int {
                auto *from = static_cast<source *>(gif->UserData);
                const auto count = std::min<size_t>(wanted, from->bytes.size() - from->at);
                std::memcpy(buffer, from->bytes.data() + from->at, count);
                from->at += count;
                return static_cast<int>(count);
            };
            int error = 0;
            GifFileType *gif = DGifOpen(&input, reader, &error);
            if (!gif) throw std::runtime_error{std::string{"sc::image::raster: not a GIF it reads ("} + GifErrorString(error) + ")"};
            struct closer {
                GifFileType *gif;
                ~closer() {
                    int ignored = 0;
                    DGifCloseFile(gif, &ignored);
                }
            } close{gif};
            if (DGifSlurp(gif) != GIF_OK || gif->ImageCount < 1)
                throw std::runtime_error{std::string{"sc::image::raster: a damaged GIF ("} + GifErrorString(gif->Error) + ")"};
            const SavedImage &frame = gif->SavedImages[0];
            const ColorMapObject *palette = frame.ImageDesc.ColorMap ? frame.ImageDesc.ColorMap : gif->SColorMap;
            if (!palette) throw std::runtime_error{"sc::image::raster: a GIF without colours"};
            int transparent = NO_TRANSPARENT_COLOR;
            GraphicsControlBlock control;
            if (DGifSavedExtensionToGCB(gif, 0, &control) == GIF_OK) transparent = control.TransparentColor;
            const int width = std::max(gif->SWidth, frame.ImageDesc.Left + frame.ImageDesc.Width);
            const int height = std::max(gif->SHeight, frame.ImageDesc.Top + frame.ImageDesc.Height);
            if (width <= 0 || height <= 0) throw std::runtime_error{"sc::image::raster: a GIF of no size"};
            cv::Mat out(height, width, CV_8UC4, cv::Scalar{0, 0, 0, 0});
            for (int y = 0; y < frame.ImageDesc.Height; ++y) {
                auto *row = out.ptr<cv::Vec4b>(frame.ImageDesc.Top + y);
                for (int x = 0; x < frame.ImageDesc.Width; ++x) {
                    const int index = frame.RasterBits[y * frame.ImageDesc.Width + x];
                    if (index == transparent || index >= palette->ColorCount) continue;
                    const GifColorType &c = palette->Colors[index];
                    row[frame.ImageDesc.Left + x] = {c.Blue, c.Green, c.Red, 255};
                }
            }
            return out;
        }

        std::optional<format> sniff(const std::string_view bytes) {
            const auto starts = [&](const std::string_view magic, const size_t at = 0) { return bytes.size() >= at + magic.size() && bytes.substr(at, magic.size()) == magic; };
            if (starts("\x89PNG\r\n\x1a\n")) return format::png;
            if (starts("\xFF\xD8\xFF")) return format::jpeg;
            if (starts("GIF87a") || starts("GIF89a")) return format::gif;
            if (starts("RIFF") && starts("WEBP", 8)) return format::webp;
            if (starts("BM")) return format::bmp;
            if (starts(std::string_view{"II*\0", 4}) || starts(std::string_view{"MM\0*", 4})) return format::tiff;
            return std::nullopt;
        }

        const char *extension_of(const format type) {
            switch (type) {
                case format::png: return ".png";
                case format::jpeg: return ".jpg";
                case format::gif: return ".gif";
                case format::webp: return ".webp";
                case format::bmp: return ".bmp";
                case format::tiff: return ".tiff";
            }
            return ".png";
        }

        std::string lower(std::string_view text) {
            std::string out{text};
            std::ranges::transform(out, out.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }
    }

    std::string_view name_of(const format type) {
        switch (type) {
            case format::png: return "PNG";
            case format::jpeg: return "JPEG";
            case format::gif: return "GIF";
            case format::webp: return "WEBP";
            case format::bmp: return "BMP";
            case format::tiff: return "TIFF";
        }
        return "PNG";
    }

    std::string_view mime_type_of(const format type) {
        switch (type) {
            case format::png: return "image/png";
            case format::jpeg: return "image/jpeg";
            case format::gif: return "image/gif";
            case format::webp: return "image/webp";
            case format::bmp: return "image/bmp";
            case format::tiff: return "image/tiff";
        }
        return "image/png";
    }

    std::optional<format> format_of(const std::filesystem::path &file) {
        const auto extension = lower(file.extension().string());
        if (extension == ".png") return format::png;
        if (extension == ".jpg" || extension == ".jpeg") return format::jpeg;
        if (extension == ".gif") return format::gif;
        if (extension == ".webp") return format::webp;
        if (extension == ".bmp") return format::bmp;
        if (extension == ".tif" || extension == ".tiff") return format::tiff;
        return std::nullopt;
    }

    color color_of(const std::string_view given) {
        auto text = given;
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
        const auto wrong = [&] { return std::invalid_argument{"'" + std::string{given} + "' isn't a colour"}; };
        if (text.empty()) throw wrong();
        if (text.front() == '#') {
            const auto digits = text.substr(1);
            if (!std::ranges::all_of(digits, [](const unsigned char c) { return std::isxdigit(c); })) throw wrong();
            const auto hex = [&](const size_t at, const size_t count) {
                const auto part = std::string{digits.substr(at, count)};
                return std::stoi(count == 1 ? part + part : part, nullptr, 16) / 255.0;
            };
            if (digits.size() == 3 || digits.size() == 4) return {hex(0, 1), hex(1, 1), hex(2, 1), digits.size() == 4 ? hex(3, 1) : 1.0};
            if (digits.size() == 6 || digits.size() == 8) return {hex(0, 2), hex(2, 2), hex(4, 2), digits.size() == 8 ? hex(6, 2) : 1.0};
            throw wrong();
        }
        const auto name = lower(text);
        const auto colour = color::from_string(name);
        // sc::color makes text it doesn't know black.
        if (colour == color::Black && name != "black" && !name.starts_with("rgb") && !name.starts_with("hsl")) throw wrong();
        return colour;
    }

    raster::raster() : impl(std::make_unique<internals>()) {}

    raster::raster(const size_i size, const color &colour) : raster() {
        if (size.width() <= 0 || size.height() <= 0) throw std::invalid_argument{"sc::image::raster: a blank image needs a width and height"};
        impl->mat = cv::Mat(size.height(), size.width(), CV_8UC4, scalar_of(colour));
    }

    raster::raster(const raster &copy_from) : raster() { *this = copy_from; }

    raster::raster(raster &&move_from) noexcept : impl(std::move(move_from.impl)) { move_from.impl = std::make_unique<internals>(); }

    raster &raster::operator=(const raster &copy_from) {
        if (this != &copy_from) {
            impl->mat = copy_from.impl->mat.clone();
            impl->type = copy_from.impl->type;
        }
        return *this;
    }

    raster &raster::operator=(raster &&move_from) noexcept {
        std::swap(impl, move_from.impl);
        return *this;
    }

    raster::~raster() = default;

    raster raster::open(const std::filesystem::path &file) {
        std::ifstream in{file, std::ios::binary};
        if (!in) throw std::runtime_error{"sc::image::raster: can't read " + file.string()};
        const std::string bytes{std::istreambuf_iterator<char>{in}, {}};
        try {
            return decode(bytes);
        } catch (const std::runtime_error &error) {
            throw std::runtime_error{std::string{error.what()} + ": " + file.string()};
        }
    }

    raster raster::decode(const std::string_view bytes) {
        const auto type = sniff(bytes);
        if (!type) throw std::runtime_error{"sc::image::raster: not a PNG, JPEG, GIF, WebP, BMP or TIFF image"};
        raster out;
        if (*type == format::gif) {
            out.impl->mat = decode_gif(bytes);
        } else {
            const cv::Mat buffer(1, static_cast<int>(bytes.size()), CV_8U, const_cast<char *>(bytes.data()));
            // JPEG has no alpha; read as colour, OpenCV turns it upright by its EXIF orientation
            // (which IMREAD_UNCHANGED leaves as it is).
            const cv::Mat read = cv::imdecode(buffer, *type == format::jpeg ? cv::IMREAD_COLOR : cv::IMREAD_UNCHANGED);
            if (read.empty()) throw std::runtime_error{std::string{"sc::image::raster: a damaged "} + std::string{name_of(*type)} + " image"};
            out.impl->mat = to_bgra(read);
        }
        out.impl->type = *type == format::gif ? format::png : *type;
        return out;
    }

    raster raster::gradient(const size_i size, const color &from, const color &to) {
        raster out{size, from};
        const double a1 = from.alpha(), a2 = to.alpha();
        const double c1[3] = {from.blue() * a1, from.green() * a1, from.red() * a1}, c2[3] = {to.blue() * a2, to.green() * a2, to.red() * a2};
        for (int y = 0; y < size.height(); ++y) {
            const double t = size.height() > 1 ? double(y) / (size.height() - 1) : 0;
            const double a = a1 + (a2 - a1) * t;
            cv::Vec4b pixel;
            for (int c = 0; c < 3; ++c) pixel[c] = a > 0 ? cv::saturate_cast<uchar>((c1[c] + (c2[c] - c1[c]) * t) / a * 255) : 0;
            pixel[3] = cv::saturate_cast<uchar>(a * 255);
            out.impl->mat.row(y).setTo(cv::Scalar{double(pixel[0]), double(pixel[1]), double(pixel[2]), double(pixel[3])});
        }
        return out;
    }

    size_i raster::size() const { return {impl->mat.cols, impl->mat.rows}; }

    bool raster::empty() const { return impl->mat.empty(); }

    format raster::format() const { return impl->type; }

    void raster::format(const image::format type) {
        if (type == format::gif) throw std::invalid_argument{"sc::image::raster: GIF isn't written; PNG is"};
        impl->type = type;
    }

    color raster::pixel(const point_i at) const {
        if (at.x() < 0 || at.y() < 0 || at.x() >= impl->mat.cols || at.y() >= impl->mat.rows) return color::Transparent;
        return color_of_pixel(impl->mat.at<cv::Vec4b>(at.y(), at.x()));
    }

    void raster::pixel(const point_i at, const color &colour) {
        if (at.x() < 0 || at.y() < 0 || at.x() >= impl->mat.cols || at.y() >= impl->mat.rows) return;
        impl->mat.at<cv::Vec4b>(at.y(), at.x()) = bgra_of(colour);
    }

    void raster::trim(const double fuzz) {
        const cv::Mat &m = impl->mat;
        if (m.empty()) return;
        const similar left_top{m.at<cv::Vec4b>(0, 0), fuzz}, right{m.at<cv::Vec4b>(0, m.cols - 1), fuzz}, bottom{m.at<cv::Vec4b>(m.rows - 1, 0), fuzz};
        int x0 = m.cols, y0 = m.rows, x1 = -1, y1 = -1;
        for (int y = 0; y < m.rows; ++y) {
            const auto *row = m.ptr<cv::Vec4b>(y);
            for (int x = 0; x < m.cols; ++x) {
                if (!left_top(row[x])) {
                    x0 = std::min(x0, x);
                    y0 = std::min(y0, y);
                }
                if (x > x1 && !right(row[x])) x1 = x;
                if (y > y1 && !bottom(row[x])) y1 = y;
            }
        }
        if (x0 > x1 || y0 > y1) return; // all one colour
        impl->mat = m(cv::Rect{x0, y0, x1 - x0 + 1, y1 - y0 + 1}).clone();
    }

    void raster::border(const color &colour, const size_i width) {
        if (impl->mat.empty()) return;
        cv::Mat out;
        cv::copyMakeBorder(impl->mat, out, width.height(), width.height(), width.width(), width.width(), cv::BORDER_CONSTANT, scalar_of(colour));
        impl->mat = out;
    }

    void raster::resize(size_i new_size) {
        const auto now = size();
        if (impl->mat.empty()) throw std::invalid_argument{"sc::image::raster: an empty image can't be resized"};
        if (new_size.width() <= 0 && new_size.height() <= 0) throw std::invalid_argument{"sc::image::raster: resized to 0x0"};
        if (new_size.width() <= 0) new_size.width(std::max(1, static_cast<int>(std::lround(double(new_size.height()) * now.width() / now.height()))));
        if (new_size.height() <= 0) new_size.height(std::max(1, static_cast<int>(std::lround(double(new_size.width()) * now.height() / now.width()))));
        if (new_size == now) return;
        const int method = new_size.width() <= now.width() && new_size.height() <= now.height() ? cv::INTER_AREA : cv::INTER_LANCZOS4;
        const cv::Size to{new_size.width(), new_size.height()};
        if (opaque(impl->mat)) {
            cv::Mat out;
            cv::resize(impl->mat, out, to, 0, 0, method);
            impl->mat = out;
            return;
        }
        cv::Mat out;
        cv::resize(premultiplied(impl->mat), out, to, 0, 0, method);
        impl->mat = straight(out);
    }

    void raster::crop(const rect_i &area) {
        const cv::Rect kept = cv::Rect{area.left(), area.top(), area.width(), area.height()} & cv::Rect{0, 0, impl->mat.cols, impl->mat.rows};
        if (kept.empty()) throw std::invalid_argument{"sc::image::raster: the crop misses the image"};
        impl->mat = impl->mat(kept).clone();
    }

    void raster::extent(const size_i new_size, const point_i at, const color &background) {
        cv::Mat canvas = raster{new_size, background}.impl->mat;
        blend(canvas, impl->mat, {at.x(), at.y()});
        impl->mat = canvas;
    }

    void raster::composite(const raster &over, const point_i at) { blend(impl->mat, over.impl->mat, {at.x(), at.y()}); }

    void raster::transparent(const color &colour, const double fuzz) {
        const similar matches{bgra_of(colour), fuzz};
        for (int y = 0; y < impl->mat.rows; ++y) {
            auto *row = impl->mat.ptr<cv::Vec4b>(y);
            for (int x = 0; x < impl->mat.cols; ++x)
                if (matches(row[x])) row[x][3] = 0;
        }
    }

    void raster::opacity(const double factor) {
        if (!(factor >= 0 && factor <= 1)) throw std::invalid_argument{"sc::image::raster: the opacity is from 0 to 1"};
        for (int y = 0; y < impl->mat.rows; ++y) {
            auto *row = impl->mat.ptr<cv::Vec4b>(y);
            for (int x = 0; x < impl->mat.cols; ++x) row[x][3] = cv::saturate_cast<uchar>(row[x][3] * factor);
        }
    }

    void raster::flip() {
        if (!impl->mat.empty()) cv::flip(impl->mat, impl->mat, 0);
    }

    void raster::flop() {
        if (!impl->mat.empty()) cv::flip(impl->mat, impl->mat, 1);
    }

    void raster::rotate(const double degrees, const color &background) {
        if (impl->mat.empty()) return;
        if (!std::isfinite(degrees)) throw std::invalid_argument{"sc::image::raster: turned by a number of degrees"};
        double turn = std::fmod(degrees, 360);
        if (turn < 0) turn += 360;
        const double quarter = std::round(turn / 90);
        if (std::abs(turn - quarter * 90) < 1e-9) {
            switch (static_cast<int>(quarter) % 4) {
                case 1: cv::rotate(impl->mat, impl->mat, cv::ROTATE_90_CLOCKWISE); break;
                case 2: cv::rotate(impl->mat, impl->mat, cv::ROTATE_180); break;
                case 3: cv::rotate(impl->mat, impl->mat, cv::ROTATE_90_COUNTERCLOCKWISE); break;
                default: break;
            }
            return;
        }
        const double radians = turn * CV_PI / 180, c = std::abs(std::cos(radians)), s = std::abs(std::sin(radians));
        const int w = impl->mat.cols, h = impl->mat.rows;
        const int nw = static_cast<int>(std::ceil(w * c + h * s - 1e-6)), nh = static_cast<int>(std::ceil(w * s + h * c - 1e-6));
        // Clockwise with y down, about the centre, which moves to the new canvas' centre.
        const double cosine = std::cos(radians), sine = std::sin(radians);
        const double cx = (w - 1) / 2.0, cy = (h - 1) / 2.0, ncx = (nw - 1) / 2.0, ncy = (nh - 1) / 2.0;
        const cv::Matx23d matrix{cosine, -sine, ncx - (cosine * cx - sine * cy), sine, cosine, ncy - (sine * cx + cosine * cy)};
        cv::Mat turned;
        cv::warpAffine(premultiplied(impl->mat), turned, matrix, {nw, nh}, cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar{0, 0, 0, 0});
        cv::Mat canvas = raster{size_i{nw, nh}, background}.impl->mat;
        blend(canvas, straight(turned), {0, 0});
        impl->mat = canvas;
    }

    void raster::draw(const line &shape, const graphics::stroke &stroke) {
        if (impl->mat.empty() || !stroke.visible()) return;
        // The line as a band stroke.width() wide with square-cut ends, a pixel's centre on its whole
        // coordinates (a 1 wide line along y = 95 fills row 95 exactly), each pixel covered by the
        // share of its 4x4 samples inside the band.
        const double x1 = shape.from().x(), y1 = shape.from().y(), x2 = shape.to().x(), y2 = shape.to().y();
        const double dx = x2 - x1, dy = y2 - y1, length = std::hypot(dx, dy), half = stroke.width() / 2;
        if (length <= 0) return;
        const double ux = dx / length, uy = dy / length;
        const int left = std::max(0, static_cast<int>(std::floor(std::min(x1, x2) - half)) - 1);
        const int right = std::min(impl->mat.cols - 1, static_cast<int>(std::ceil(std::max(x1, x2) + half)) + 1);
        const int top = std::max(0, static_cast<int>(std::floor(std::min(y1, y2) - half)) - 1);
        const int bottom = std::min(impl->mat.rows - 1, static_cast<int>(std::ceil(std::max(y1, y2) + half)) + 1);
        if (left > right || top > bottom) return;
        cv::Mat coverage = cv::Mat::zeros(bottom - top + 1, right - left + 1, CV_8U);
        constexpr int samples = 4;
        for (int y = top; y <= bottom; ++y) {
            auto *row = coverage.ptr<uchar>(y - top);
            for (int x = left; x <= right; ++x) {
                int inside = 0;
                for (int sy = 0; sy < samples; ++sy)
                    for (int sx = 0; sx < samples; ++sx) {
                        const double px = x - 0.5 + (sx + 0.5) / samples - x1, py = y - 0.5 + (sy + 0.5) / samples - y1;
                        const double along = px * ux + py * uy, across = std::abs(-px * uy + py * ux);
                        if (along >= 0 && along <= length && across <= half) ++inside;
                    }
                row[x - left] = static_cast<uchar>(inside * 255 / (samples * samples));
            }
        }
        const cv::Mat ink(coverage.size(), CV_8UC4, scalar_of(stroke.colour()));
        blend(impl->mat, ink, {left, top}, &coverage);
    }

    std::string raster::encoded(const image::format type, const int quality) const {
        if (impl->mat.empty()) throw std::invalid_argument{"sc::image::raster: an empty image isn't written"};
        if (type == format::gif) throw std::invalid_argument{"sc::image::raster: GIF isn't written; PNG is"};
        if (quality < 1 || quality > 100) throw std::invalid_argument{"sc::image::raster: the quality is 1 to 100"};
        cv::Mat out;
        if (type == format::jpeg || type == format::bmp) {
            // No alpha: laid on white.
            cv::Mat white(impl->mat.size(), CV_8UC4, cv::Scalar{255, 255, 255, 255});
            blend(white, impl->mat, {0, 0});
            cv::cvtColor(white, out, cv::COLOR_BGRA2BGR);
        } else if (opaque(impl->mat)) {
            cv::cvtColor(impl->mat, out, cv::COLOR_BGRA2BGR);
        } else {
            out = impl->mat;
        }
        std::vector<int> settings;
        if (type == format::jpeg) settings = {cv::IMWRITE_JPEG_QUALITY, quality};
        if (type == format::webp) settings = {cv::IMWRITE_WEBP_QUALITY, quality == 100 ? 101 : quality};
        std::vector<uchar> bytes;
        if (!cv::imencode(extension_of(type), out, bytes, settings))
            throw std::runtime_error{std::string{"sc::image::raster: can't write "} + std::string{name_of(type)}};
        return {bytes.begin(), bytes.end()};
    }

    std::string raster::encoded(const int quality) const { return encoded(impl->type, quality); }

    void raster::save(const std::filesystem::path &file, const int quality) const {
        const auto type = format_of(file);
        if (!type) throw std::invalid_argument{"sc::image::raster: no image format for " + file.string()};
        const auto bytes = encoded(*type, quality);
        std::ofstream out{file, std::ios::binary | std::ios::trunc};
        if (!out.write(bytes.data(), static_cast<std::streamsize>(bytes.size())) || !out.flush())
            throw std::runtime_error{"sc::image::raster: can't write " + file.string()};
    }
}

#include <sc/image/opencv.h>
#include "internals.h"
#include <sc/core/core.h>
#include <sc/graphics/font_face.h>
#include <optional>
#include <algorithm>
#include <filesystem>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <span>
#include <utility>
#include <vector>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/dnn.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/calib3d.hpp>
#include <opencv2/core/utils/logger.hpp>
#include <atomic>
#include <cstdlib> // setenv
#ifdef __linux__
#include <cstdio>
#include <dlfcn.h>
#include <jpeglib.h>
#endif

namespace {
    std::atomic<int> image_log_level{static_cast<int>(sc::log_level::warning)};
}

void sc::image::log_level(const sc::log_level level) {
    image_log_level.store(static_cast<int>(level), std::memory_order_relaxed);
    // OpenCV's own messages ("[ WARN:0@93.9] ... GStreamer warning") follow the same level. So do
    // FFmpeg's ("moov atom not found", a video cut short) below warning, through OpenCV's setting
    // for them, which OpenCV reads when it opens the first video: so set the level before that.
    using namespace cv::utils::logging;
    const auto opencv = level >= sc::log_level::debug ? LOG_LEVEL_DEBUG
                        : level >= sc::log_level::info ? LOG_LEVEL_INFO
                        : level >= sc::log_level::warning ? LOG_LEVEL_WARNING
                        : level >= sc::log_level::error ? LOG_LEVEL_ERROR
                        : LOG_LEVEL_FATAL;
    setLogLevel(opencv);
    if (level < sc::log_level::warning) setenv("OPENCV_FFMPEG_LOGLEVEL", "-8", 1); // AV_LOG_QUIET
}

sc::log_level sc::image::log_level() {
    return static_cast<sc::log_level>(image_log_level.load(std::memory_order_relaxed));
}

#ifdef __linux__
// OpenCV reads JPEGs with the system's libjpeg and keeps its default message output, which writes
// warnings (a damaged file read as far as it goes) to stderr. OpenCV has no setting for that, so
// this takes the place of libjpeg's jpeg_std_error() (found first, as it's in this library or the
// program): it sets things up as libjpeg's own does, then sends messages through image's log
// level. libjpeg's errors don't come here: OpenCV handles those itself.
namespace {
    using std_error_function = jpeg_error_mgr *(*)(jpeg_error_mgr *);
    void (*libjpeg_output)(j_common_ptr) = nullptr; // libjpeg's own output_message

    void output_message(const j_common_ptr info) {
        if (image_log_level.load(std::memory_order_relaxed) >= static_cast<int>(sc::log_level::warning) && libjpeg_output)
            libjpeg_output(info);
    }
}

extern "C" __attribute__((visibility("default"))) jpeg_error_mgr *jpeg_std_error(jpeg_error_mgr *err) {
    static const auto libjpeg = [] {
        auto found = reinterpret_cast<std_error_function>(dlvsym(RTLD_NEXT, "jpeg_std_error", "LIBJPEG_8.0"));
        if (!found) found = reinterpret_cast<std_error_function>(dlsym(RTLD_NEXT, "jpeg_std_error"));
        return found;
    }();
    if (!libjpeg) { // can't happen while libjpeg is loaded, which a caller of this needs
        std::fputs("sc-image: libjpeg's jpeg_std_error not found\n", stderr);
        std::abort();
    }
    jpeg_error_mgr *const result = libjpeg(err);
    libjpeg_output = result->output_message;
    result->output_message = output_message;
    return result;
}
#endif

namespace {
    cv::Point cvpoint(const sc::point_i &rhs) {
        return {rhs.x(), rhs.y()};
    }

    cv::Size cvsize(const sc::size_i &rhs) {
        return {rhs.width(), rhs.height()};
    }

    // Only the format's own quality setting: OpenCV warns about any other. extension is lowercase,
    // with its dot.
    std::vector<int> quality_settings(const std::string &extension, const int quality) {
        const int q = std::clamp(quality, 1, 100);
        if (extension == ".jpg" || extension == ".jpeg") return {cv::IMWRITE_JPEG_QUALITY, q};
        if (extension == ".webp") return {cv::IMWRITE_WEBP_QUALITY, q};
        return {};
    }
}

namespace sc::image {
    picture::picture() : impl(std::make_unique<impl::internals>()) {
    }

    picture::picture(const std::string &filename) : impl(std::make_unique<impl::internals>()) {
        const std::string png_signature{"\x89PNG\r\n\x1A\n", 8};
        if (filename.substr(0, 8) == png_signature) {
            std::vector<uchar> buffer(filename.begin(), filename.end());
            impl->image_mat = cv::imdecode(buffer, cv::ImreadModes::IMREAD_COLOR);
        } else {
            impl->image_mat = cv::imread(filename);
        }
        if (impl->image_mat.empty()) throw std::runtime_error{"Could not open image " + filename};
        size_ = {impl->image_mat.cols, impl->image_mat.rows};
    }

    picture::picture(const size_i size, const color &colour) : impl(std::make_unique<impl::internals>()) {
        if (size.width() <= 0 || size.height() <= 0) throw std::invalid_argument{"sc::image: a blank image needs a size above 0"};
        const auto channel = [](const double v) { return std::clamp(v, 0.0, 1.0) * 255; };
        impl->image_mat = cv::Mat(size.height(), size.width(), CV_8UC3, cv::Scalar{channel(colour.blue()), channel(colour.green()), channel(colour.red())});
        size_ = size;
    }

    std::string picture::encoded(const std::string &type, const int quality) const {
        const auto extension = sc::lowercase(type.starts_with('.') ? type : "." + type);
        const auto settings = quality_settings(extension, quality);
        std::vector<uchar> bytes;
        bool done = false;
        try {
            done = !impl->image_mat.empty() && cv::imencode(extension, impl->image_mat, bytes, settings);
        } catch (const cv::Exception &) { // an extension OpenCV has no encoder for
        }
        if (!done) throw std::runtime_error{"sc::image: can't encode as " + type};
        return {bytes.begin(), bytes.end()};
    }

    picture picture::from_blob(const float *blob, const int width, const int height) {
        return from_blob(blob, width, height, 3);
    }

    picture picture::from_blob(const float *blob, const int width, const int height, const int channels) {
        return from_blob(blob, width, height, channels, 1.0 / 255.0, 0.0, true);
    }

    picture picture::from_blob(const float *blob, const int width, const int height,
                           const double scale, const double mean, const bool swap_rb) {
        return from_blob(blob, width, height, 3, scale, mean, swap_rb);
    }

    picture picture::from_blob(const float *blob, const int width, const int height, const int channels,
                           const double scale, const double mean, const bool swap_rb) {
        if (!blob) throw std::invalid_argument{"Image blob cannot be null"};
        if (width <= 0 || height <= 0) throw std::invalid_argument{"Image blob dimensions must be positive"};
        if (channels != 1 && channels != 3)
            throw std::invalid_argument{"Image blob must have one or three channels"};
        if (!std::isfinite(scale) || scale == 0.0 || !std::isfinite(mean))
            throw std::invalid_argument{"Image blob scale must be finite and non-zero, and mean must be finite"};

        picture result;
        result.impl->image_mat.create(height, width, channels == 1 ? CV_8UC1 : CV_8UC3);
        const size_t pixel_count = static_cast<size_t>(width) * height;
        if (channels == 1) {
            auto *pixels = result.impl->image_mat.ptr<uchar>();
            for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
                const float value = blob[pixel];
                if (!std::isfinite(value))
                    throw std::invalid_argument{"Image blob values must be finite"};
                const double pixel_value = std::clamp(static_cast<double>(value) / scale + mean, 0.0, 255.0);
                pixels[pixel] = cv::saturate_cast<uchar>(pixel_value);
            }
        } else {
            for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
                auto &bgr = result.impl->image_mat.ptr<cv::Vec3b>()[pixel];
                for (int channel = 0; channel < 3; ++channel) {
                    const float value = blob[static_cast<size_t>(channel) * pixel_count + pixel];
                    if (!std::isfinite(value))
                        throw std::invalid_argument{"Image blob values must be finite"};
                    const double pixel_value = std::clamp(static_cast<double>(value) / scale + mean, 0.0, 255.0);
                    const auto channel_value = cv::saturate_cast<uchar>(pixel_value);
                    const auto bgr_channel = swap_rb ? 2 - channel : channel;
                    bgr[bgr_channel] = channel_value;
                }
            }
        }
        result.size_ = {width, height};
        return result;
    }

    picture::picture(const picture &copy_from) : impl(std::make_unique<impl::internals>()) {
        impl->image_mat = copy_from.impl->image_mat.clone();
        impl->blob_mat = copy_from.impl->blob_mat.clone();
        impl->blob_shape = copy_from.impl->blob_shape;
        impl->blob_data = impl->blob_mat.empty()
                              ? std::span<float>{}
                              : std::span<float>{impl->blob_mat.ptr<float>(), impl->blob_mat.total()};
        impl->padding = copy_from.impl->padding;
        size_ = copy_from.size_;
    }

    picture::picture(picture &&move_from) noexcept = default;

    picture &picture::operator=(const picture &copy_from) {
        if (this == &copy_from) return *this;
        picture copy{copy_from};
        std::swap(impl, copy.impl);
        std::swap(size_, copy.size_);
        return *this;
    }

    picture &picture::operator=(picture &&move_from) noexcept = default;

    void picture::image_changed() {
        impl->padding = {0, 0};
        impl->blob_mat.release();
        impl->blob_data = {};
        impl->blob_shape.clear();
        size_ = {impl->image_mat.cols, impl->image_mat.rows};
    }

    picture::~picture() = default;

    size_i picture::size() const {
        return size_;
    }

    size_i picture::cropped_size() const {
        return size_ - padding() * 2;
    }

    size_i picture::padding() const {
        return impl->padding;
    }

    bool picture::empty() const {
        return !impl || impl->image_mat.empty();
    }

    int picture::channels() const {
        return empty() ? 0 : impl->image_mat.channels();
    }

    void picture::channels(const int new_channels) {
        if (new_channels != 1 && new_channels != 3)
            throw std::invalid_argument{"Image channels must be one or three"};
        if (empty()) throw std::invalid_argument{"Cannot convert an empty image"};
        if (new_channels == channels()) return;

        const int conversion = new_channels == 1 ? cv::COLOR_BGR2GRAY : cv::COLOR_GRAY2BGR;
        cv::cvtColor(impl->image_mat, impl->image_mat, conversion);
        impl->blob_mat.release();
        impl->blob_data = {};
        impl->blob_shape.clear();
    }

    bool picture::save(const std::string &filename) const {
        return cv::imwrite(filename, impl->image_mat);
    }

    bool picture::save(const std::string &filename, const int quality) const {
        const auto extension = sc::lowercase(std::filesystem::path{filename}.extension().string());
        return cv::imwrite(filename, impl->image_mat, quality_settings(extension, quality));
    }

    picture picture::resized(const size_i new_size) const {
        picture result{*this};
        result.resize_to(new_size);
        return result;
    }

    std::vector<polygon_i> picture::find_contours(const int method) const {
        std::vector<std::vector<cv::Point> > cv_contours;
        cv::Mat input;
        if (impl->image_mat.channels() == 1) input = impl->image_mat.clone();
        else cv::cvtColor(impl->image_mat, input, cv::COLOR_BGR2GRAY);
        cv::findContours(input, cv_contours, cv::RETR_EXTERNAL, method);
        std::vector<polygon_i> contours;
        contours.reserve(cv_contours.size());
        for (const auto &cv_contour: cv_contours) {
            std::vector<point_i> points;
            points.reserve(cv_contour.size());
            for (const auto &point: cv_contour) points.emplace_back(point.x, point.y);
            contours.emplace_back(std::move(points));
        }
        return contours;
    }

    std::vector<rotated_rect> picture::find_min_area_rects(const double minimum_area, const int method) const {
        if (!std::isfinite(minimum_area) || minimum_area < 0)
            throw std::invalid_argument{"Minimum contour rectangle area must be finite and non-negative"};
        const auto contours = find_contours(method);
        std::vector<rotated_rect> rectangles;
        rectangles.reserve(contours.size());
        for (const auto &contour: contours) {
            if (contour.empty()) continue;
            std::vector<cv::Point> cv_contour;
            cv_contour.reserve(contour.size());
            for (const auto &point: contour) cv_contour.push_back(cvpoint(point));

            const cv::RotatedRect rectangle = cv::minAreaRect(cv_contour);
            if (static_cast<double>(rectangle.size.width) * rectangle.size.height < minimum_area) continue;
            cv::Point2f vertices[4];
            rectangle.points(vertices);
            std::vector<point_i> corners;
            corners.reserve(4);
            for (const auto &vertex: vertices)
                corners.emplace_back(cvRound(vertex.x), cvRound(vertex.y));
            rectangles.emplace_back(static_cast<rotated_rect>(polygon_i{std::move(corners)}));
        }
        return rectangles;
    }

    picture picture::side_by_side(const picture &left, const picture &right) {
        if (left.empty() || right.empty())
            throw std::invalid_argument{"Cannot join empty images"};
        if (left.size_.height() != right.size_.height())
            throw std::invalid_argument{"Images must have equal heights"};
        picture result;
        cv::hconcat(left.impl->image_mat, right.impl->image_mat, result.impl->image_mat);
        result.size_ = {result.impl->image_mat.cols, result.impl->image_mat.rows};
        return result;
    }

    void picture::resize_to(size_i new_size) {
        if (new_size.width() <= 0 && new_size.height() <= 0) throw std::invalid_argument{"Image size must be positive"};
        if (new_size.width() <= 0) new_size.width(new_size.height() * size_.width() / size_.height());
        if (new_size.height() <= 0) new_size.height(new_size.width() * size_.height() / size_.width());
        cv::resize(impl->image_mat, impl->image_mat, cvsize(new_size), 0, 0, cv::INTER_LINEAR);
        image_changed();
    }

    picture picture::cropped(const rect_i &area) const {
        const rect_i bounds{0, 0, size_.width(), size_.height()};
        if (area.left() < bounds.left() || area.top() < bounds.top()
            || area.right() > bounds.right() || area.bottom() > bounds.bottom()
            || area.width() <= 0 || area.height() <= 0)
            throw std::invalid_argument{"Crop area is outside the image"};

        picture result;
        result.impl->image_mat = impl->image_mat(
            cv::Rect(area.left(), area.top(), area.width(), area.height())).clone();
        result.size_ = {area.width(), area.height()};
        return result;
    }

    picture picture::deskewed(const rotated_rect &bounds) const {
        if (empty()) throw std::invalid_argument{"Cannot crop an empty image"};
        if (!std::isfinite(bounds.width()) || !std::isfinite(bounds.height()) ||
            !std::isfinite(bounds.angle()) || bounds.width() <= 0 || bounds.height() <= 0)
            throw std::invalid_argument{"Rotated rectangle must have finite positive dimensions and angle"};

        const sc::rect bounding_box = static_cast<sc::rect>(bounds);
        if (!std::isfinite(bounding_box.left()) || !std::isfinite(bounding_box.top()) ||
            !std::isfinite(bounding_box.right()) || !std::isfinite(bounding_box.bottom()))
            throw std::invalid_argument{"Rotated rectangle bounds must be finite"};
        const int left = static_cast<int>(std::clamp(std::floor(bounding_box.left()), 0.0,
                                                     static_cast<double>(size_.width())));
        const int top = static_cast<int>(std::clamp(std::floor(bounding_box.top()), 0.0,
                                                    static_cast<double>(size_.height())));
        const int right = static_cast<int>(std::clamp(std::ceil(bounding_box.right()), 0.0,
                                                      static_cast<double>(size_.width())));
        const int bottom = static_cast<int>(std::clamp(std::ceil(bounding_box.bottom()), 0.0,
                                                       static_cast<double>(size_.height())));
        if (right <= left || bottom <= top) throw std::invalid_argument{"Rotated rectangle is outside the image"};
        const cv::Rect source_bounds{left, top, right - left, bottom - top};
        cv::Mat source_crop = impl->image_mat(source_bounds);
        const cv::Point2f crop_center{
            static_cast<float>(bounds.center().x() - source_bounds.x),
            static_cast<float>(bounds.center().y() - source_bounds.y)
        };
        cv::Mat transform = cv::getRotationMatrix2D(crop_center, bounds.angle(), 1.0);
        const double radians = bounds.angle() * std::numbers::pi / 180.0;
        const int rotated_width = std::max(1, cvRound(source_crop.cols * std::abs(std::cos(radians)) +
                                                      source_crop.rows * std::abs(std::sin(radians))));
        const int rotated_height = std::max(1, cvRound(source_crop.rows * std::abs(std::cos(radians)) +
                                                       source_crop.cols * std::abs(std::sin(radians))));
        transform.at<double>(0, 2) += (rotated_width - source_crop.cols) / 2.0;
        transform.at<double>(1, 2) += (rotated_height - source_crop.rows) / 2.0;
        cv::Mat rotated;
        cv::warpAffine(source_crop, rotated, transform, {rotated_width, rotated_height});

        const int crop_width = std::max(1, cvRound(bounds.width()));
        const int crop_height = std::max(1, cvRound(bounds.height()));
        const cv::Point output_center{rotated.cols / 2, rotated.rows / 2};
        const cv::Rect crop_bounds{
            output_center.x - crop_width / 2,
            output_center.y - crop_height / 2,
            crop_width,
            crop_height
        };
        const cv::Rect valid_crop = crop_bounds & cv::Rect{0, 0, rotated.cols, rotated.rows};
        if (valid_crop.empty()) throw std::invalid_argument{"Rotated polygon is outside the image"};

        picture result;
        result.impl->image_mat = rotated(valid_crop).clone();
        result.size_ = {valid_crop.width, valid_crop.height};
        return result;
    }

    namespace {
        // An sc::color (0..1, RGB) as OpenCV wants it for this image: BGR, or grey. Alpha is
        // ignored: OpenCV draws opaque.
        cv::Scalar cvcolor(const color &colour, const int channels) {
            const double red = colour.red() * 255, green = colour.green() * 255, blue = colour.blue() * 255;
            if (channels == 1) return cv::Scalar{0.299 * red + 0.587 * green + 0.114 * blue};
            return cv::Scalar{blue, green, red, 255};
        }

        int thickness(const double width) { return std::max(1, static_cast<int>(std::lround(width))); }

        // The installed face that draws font's text, as outlines: none when no outline font is
        // installed (or only a colour one), and then OpenCV's Hershey font stands in.
        std::optional<graphics::font_face> outline_face(const graphics::font &spec) {
            auto face = spec.face();
            if (face && !face->outline("H", 16).empty()) return face;
            return std::nullopt;
        }

        // The Hershey font that stands in for font: face, scale for font.size pixels high, and stroke.
        struct hershey {
            int face;
            double scale;
            int thickness;

            explicit hershey(const graphics::font &font) {
                const bool bold = font.weight >= 600;
                face = font.family == "serif" ? (bold ? cv::FONT_HERSHEY_TRIPLEX : cv::FONT_HERSHEY_COMPLEX)
                                              : (bold ? cv::FONT_HERSHEY_DUPLEX : cv::FONT_HERSHEY_SIMPLEX);
                if (font.italic) face |= cv::FONT_ITALIC;
                // Strokes about a fifteenth of the size, heavier for bold.
                thickness = std::max(1, static_cast<int>(std::lround(font.size / (bold ? 10.0 : 15.0))));
                scale = cv::getFontScaleFromHeight(face, std::max(1, static_cast<int>(std::lround(font.size))), thickness);
            }

            [[nodiscard]] cv::Size size(const std::string &content) const {
                int baseline = 0;
                return cv::getTextSize(content, face, scale, thickness, &baseline);
            }
        };

        cv::Point pixel(const point &value) {
            return {detail::polygon_coordinate(value.x()), detail::polygon_coordinate(value.y())};
        }
    }

    namespace {
        // Fills drawn by coverage: how much of each pixel of area, 0 to 1 (CV_32F), the shape covers,
        // antialiased; then a colour or a gradient blended in by it.
        using outlines = std::vector<std::vector<cv::Point> >;

        cv::Rect bounds_within(const outlines &shape, const cv::Mat &target) {
            cv::Rect area;
            for (const auto &outline: shape)
                if (!outline.empty()) area |= cv::boundingRect(outline);
            return area & cv::Rect{0, 0, target.cols, target.rows};
        }

        cv::Mat coverage_of(const cv::Mat &mask) {
            cv::Mat coverage;
            mask.convertTo(coverage, CV_32F, 1.0 / 255);
            return coverage;
        }

        // Even-odd, as OpenCV's fillPoly() fills: every crossing toggles.
        cv::Mat coverage_even_odd(const outlines &shape, const cv::Rect &area) {
            cv::Mat mask = cv::Mat::zeros(area.size(), CV_8U);
            cv::fillPoly(mask, shape, cv::Scalar{255}, cv::LINE_AA, 0, -area.tl());
            return coverage_of(mask);
        }

        // Nonzero, which fillPoly() can't do: each outline's coverage added with the sign of its
        // direction, so outlines wound the same way add up and one wound the other way cuts a hole.
        cv::Mat coverage_nonzero(const outlines &shape, const cv::Rect &area) {
            cv::Mat winding = cv::Mat::zeros(area.size(), CV_32F);
            for (const auto &outline: shape) {
                if (outline.size() < 3) continue;
                cv::Mat one = cv::Mat::zeros(area.size(), CV_8U);
                cv::fillPoly(one, outlines{outline}, cv::Scalar{255}, cv::LINE_AA, 0, -area.tl());
                winding += coverage_of(one) * (cv::contourArea(outline, true) >= 0 ? 1.0 : -1.0);
            }
            return cv::min(cv::abs(winding), 1.0);
        }

        // target(area) blended towards painted by coverage.
        void blend(cv::Mat &target, const cv::Rect &area, cv::Mat coverage, const cv::Mat &painted) {
            if (target.channels() > 1) cv::merge(std::vector<cv::Mat>(target.channels(), coverage), coverage);
            cv::Mat under;
            target(area).convertTo(under, CV_32F);
            cv::Mat blended = under + (painted - under).mul(coverage);
            blended.convertTo(target(area), target.type());
        }

        // The fill's colours over area: flat, or a gradient's (linear or radial) at each pixel's centre;
        // where a radial one paints nothing (outside its cone), its middle colour (alpha is applied by
        // translucent(); a gradient's stops' alphas are still ignored).
        cv::Mat fill_colours(const sc::graphics::fill &fill, const cv::Rect &area, const int channels) {
            const int type = CV_MAKETYPE(CV_32F, channels);
            if (!fill.gradient()) return {area.size(), type, cvcolor(fill.colour(), channels)};
            const auto &gradient = *fill.gradient();
            cv::Mat colours{area.size(), type};
            for (int y = 0; y < area.height; ++y) {
                auto *row = colours.ptr<float>(y);
                for (int x = 0; x < area.width; ++x) {
                    const auto here = cvcolor(gradient.colour_at(sc::point{area.x + x + 0.5, area.y + y + 0.5}).value_or(fill.colour()), channels);
                    for (int c = 0; c < channels; ++c) row[x * channels + c] = static_cast<float>(here[c]);
                }
            }
            return colours;
        }

        // Fills shape by fill (its rule for several outlines), blended in by coverage.
        void fill_outlines(cv::Mat &target, const outlines &shape, const sc::graphics::fill &fill) {
            const cv::Rect area = bounds_within(shape, target);
            if (area.empty()) return;
            const bool nonzero = fill.rule() == graphics::fill_rule::nonzero && shape.size() > 1;
            blend(target, area, nonzero ? coverage_nonzero(shape, area) : coverage_even_odd(shape, area), fill_colours(fill, area, target.channels()));
        }
    }

    namespace {
        // Runs paint on the image, or, inside a clip, on a copy that's blended back through the
        // clip's mask (antialiased, so the clip's edge is smooth).
        template<typename Paint>
        void clipped(impl::internals &in, Paint paint) {
            if (in.clips.empty() || in.clips.back().size() != in.image_mat.size()) {
                paint(in.image_mat);
                return;
            }
            const cv::Mat &mask = in.clips.back();
            const cv::Rect area = cv::boundingRect(mask);
            if (area.empty()) return; // the clip shows nothing
            cv::Mat copy = in.image_mat.clone();
            paint(copy);
            cv::Mat painted;
            copy(area).convertTo(painted, CV_32F);
            blend(in.image_mat, area, coverage_of(mask(area)), painted);
        }

        // Runs paint at opacity (a colour's alpha; OpenCV's drawing ignores it): as it is when opaque,
        // else on a copy that's blended back by opacity.
        template<typename Paint>
        void translucent(impl::internals &in, const double opacity, Paint paint) {
            if (opacity <= 0) return;
            if (opacity >= 1) {
                clipped(in, paint);
                return;
            }
            clipped(in, [&](cv::Mat &target) {
                cv::Mat copy = target.clone();
                paint(copy);
                cv::addWeighted(copy, opacity, target, 1 - opacity, 0, target);
            });
        }

        // How opaque a fill is: its colour's alpha (a gradient's stops' alphas are still ignored).
        double opacity_of(const sc::graphics::fill &fill) { return fill.gradient() ? 1 : fill.colour().alpha(); }

        // Glyph outlines filled nonzero, as fonts are drawn: at four times the resolution without
        // antialiasing (exact winding), then scaled down by area, so each pixel's coverage is how much
        // of it the glyphs take. (fillPoly's own antialiasing spreads edges outward by about half a
        // pixel, which makes straight stems heavier than curves at text sizes.)
        void fill_glyphs(cv::Mat &target, const path &glyphs, const sc::graphics::fill &fill) {
            constexpr int samples = 4, shift = 4;
            constexpr double scale = samples * (1 << shift);
            const rect box = glyphs.bounds();
            const int left = static_cast<int>(std::floor(box.left())) - 1, top = static_cast<int>(std::floor(box.top())) - 1;
            const cv::Rect area = cv::Rect{left, top, static_cast<int>(std::ceil(box.right())) - left + 2, static_cast<int>(std::ceil(box.bottom())) - top + 2} &
                                  cv::Rect{0, 0, target.cols, target.rows};
            if (area.empty()) return;
            const cv::Size fine{area.width * samples, area.height * samples};
            cv::Mat winding = cv::Mat::zeros(fine, CV_16S);
            for (const auto &[points, closed]: glyphs.flattened()) {
                if (points.size() < 3) continue;
                std::vector<cv::Point> outline;
                outline.reserve(points.size());
                for (const auto &at: points) outline.emplace_back(cvRound((at.x() - area.x) * scale), cvRound((at.y() - area.y) * scale));
                cv::Mat one = cv::Mat::zeros(fine, CV_8U);
                cv::fillPoly(one, outlines{outline}, cv::Scalar{1}, cv::LINE_8, shift);
                cv::Mat signed_one;
                one.convertTo(signed_one, CV_16S, cv::contourArea(outline, true) >= 0 ? 1 : -1);
                winding += signed_one;
            }
            cv::Mat inside = (winding != 0), coverage; // 255 where any outline winds
            cv::resize(inside, coverage, area.size(), 0, 0, cv::INTER_AREA);
            blend(target, area, coverage_of(coverage), fill_colours(fill, area, target.channels()));
        }
    }

    namespace {
        // A bitmap decoded: its colours as the target's channels, and its alpha (opaque when it has
        // none), both 8-bit.
        std::pair<cv::Mat, cv::Mat> decoded(const graphics::bitmap &picture, const int channels) {
            const std::vector<uchar> bytes(picture.bytes().begin(), picture.bytes().end());
            cv::Mat read = cv::imdecode(bytes, cv::IMREAD_UNCHANGED);
            if (read.empty()) throw std::runtime_error("sc::image: can't decode the bitmap");
            if (read.depth() != CV_8U) read.convertTo(read, CV_8U, read.depth() == CV_16U ? 1.0 / 257 : 1);
            cv::Mat alpha{read.size(), CV_8U, cv::Scalar{255}};
            if (read.channels() == 2 || read.channels() == 4) {
                std::vector<cv::Mat> planes;
                cv::split(read, planes);
                alpha = planes.back();
                planes.pop_back();
                cv::merge(planes, read);
            }
            cv::Mat colours;
            if (read.channels() == channels) colours = read;
            else if (channels == 1) cv::cvtColor(read, colours, cv::COLOR_BGR2GRAY);
            else if (read.channels() == 1) cv::cvtColor(read, colours, channels == 4 ? cv::COLOR_GRAY2BGRA : cv::COLOR_GRAY2BGR);
            else cv::cvtColor(read, colours, cv::COLOR_BGR2BGRA);
            return {colours, alpha};
        }
    }

    void picture::paint_bitmap(const graphics::bitmap &picture, const transform &placement) {
        if (empty()) return;
        const auto [colours, alpha] = decoded(picture, impl->image_mat.channels());
        const rect box = placement.apply(rect{0, 0, 1, 1}).bounds();
        const int left = static_cast<int>(std::floor(box.left())), top = static_cast<int>(std::floor(box.top()));
        const cv::Rect area = cv::Rect{left, top, static_cast<int>(std::ceil(box.right())) - left, static_cast<int>(std::ceil(box.bottom())) - top} &
                              cv::Rect{0, 0, impl->image_mat.cols, impl->image_mat.rows};
        if (area.empty()) return;
        // From the bitmap's pixels to area's, pixel centres to pixel centres.
        const transform pixels = transform::translate(0.5, 0.5)
                .then(transform::scale(1 / picture.size().width(), 1 / picture.size().height()))
                .then(placement)
                .then(transform::translate(-0.5 - area.x, -0.5 - area.y));
        const cv::Mat matrix{cv::Matx23d{pixels.a(), pixels.c(), pixels.e(), pixels.b(), pixels.d(), pixels.f()}};
        // Colours and alpha resampled with their edges carried on; where it ends is the placed
        // square's own (antialiased) edge, as a polygon's is.
        cv::Mat warped, opacity;
        cv::warpAffine(colours, warped, matrix, area.size(), cv::INTER_LINEAR, cv::BORDER_REPLICATE);
        cv::warpAffine(alpha, opacity, matrix, area.size(), cv::INTER_LINEAR, cv::BORDER_REPLICATE);
        warped.convertTo(warped, CV_MAKETYPE(CV_32F, warped.channels()));
        std::vector<cv::Point> corners;
        for (const point &corner: {point{0, 0}, point{1, 0}, point{1, 1}, point{0, 1}}) corners.push_back(pixel(placement.apply(corner)));
        const cv::Mat coverage = coverage_even_odd(outlines{corners}, area).mul(coverage_of(opacity));
        clipped(*impl, [&](cv::Mat &target) { blend(target, area, coverage, warped); });
    }

    void picture::paint_polygon(const polygon &shape, const sc::graphics::appearance &look) {
        if (empty()) return;
        const auto &stroke = look.stroke();
        const auto &fill = look.fill();
        std::vector<cv::Point> points;
        points.reserve(shape.size());
        for (const auto &point: shape) points.push_back(pixel(point));
        const std::vector<std::vector<cv::Point> > outline{points};
        if (fill.visible())
            translucent(*impl, opacity_of(fill), [&](cv::Mat &target) {
                if (fill.gradient()) fill_outlines(target, outline, fill);
                else cv::fillPoly(target, outline, cvcolor(fill.colour(), channels()), cv::LINE_AA);
            });
        if (stroke.visible())
            translucent(*impl, stroke.colour().alpha(), [&](cv::Mat &target) {
                cv::polylines(target, outline, true, cvcolor(stroke.colour(), channels()), thickness(stroke.width()), cv::LINE_AA);
            });
    }

    void picture::paint_circle(const sc::circle &shape, const sc::graphics::appearance &look) {
        if (empty()) return;
        const auto &stroke = look.stroke();
        const auto &fill = look.fill();
        const auto centre = pixel(shape.center());
        const int radius = detail::polygon_coordinate(shape.radius());
        if (fill.visible()) translucent(*impl, opacity_of(fill), [&](cv::Mat &target) {
            if (fill.gradient()) {
                const cv::Rect area = cv::Rect{centre.x - radius - 1, centre.y - radius - 1, 2 * radius + 3, 2 * radius + 3} &
                                      cv::Rect{0, 0, target.cols, target.rows};
                if (!area.empty()) {
                    cv::Mat mask = cv::Mat::zeros(area.size(), CV_8U);
                    cv::circle(mask, centre - area.tl(), radius, cv::Scalar{255}, cv::FILLED, cv::LINE_AA);
                    blend(target, area, coverage_of(mask), fill_colours(fill, area, target.channels()));
                }
            } else {
                cv::circle(target, centre, radius, cvcolor(fill.colour(), channels()), cv::FILLED, cv::LINE_AA);
            }
        });
        if (stroke.visible())
            translucent(*impl, stroke.colour().alpha(), [&](cv::Mat &target) {
                cv::circle(target, centre, radius, cvcolor(stroke.colour(), channels()), thickness(stroke.width()), cv::LINE_AA);
            });
    }

    void picture::paint_line(const sc::line &shape, const sc::graphics::stroke &stroke) {
        if (empty()) return;
        translucent(*impl, stroke.colour().alpha(), [&](cv::Mat &target) {
            cv::line(target, pixel(shape.from()), pixel(shape.to()), cvcolor(stroke.colour(), channels()), thickness(stroke.width()), cv::LINE_AA);
        });
    }

    void picture::paint_text(const sc::graphics::text &sample, const sc::graphics::fill &fill) {
        if (empty() || sample.content.empty()) return;
        // The font's own glyphs, as they're measured (text-anchor, layout).
        if (const auto face = outline_face(sample.font)) {
            const path glyphs = face->outline(sample.content, sample.font.size, sample.position);
            if (!glyphs.empty()) translucent(*impl, opacity_of(fill), [&](cv::Mat &target) { fill_glyphs(target, glyphs, fill); });
            return;
        }
        // No outline font installed: OpenCV's Hershey stroke font.
        const hershey font{sample.font};
        translucent(*impl, opacity_of(fill), [&](cv::Mat &target) {
            cv::putText(target, sample.content, pixel(sample.position), font.face, font.scale, cvcolor(fill.colour(), channels()), font.thickness,
                        cv::LINE_AA);
        });
    }

    void picture::paint_path(const path &shape, const sc::graphics::appearance &look) {
        if (empty()) return;
        const auto &stroke = look.stroke();
        const auto &fill = look.fill();
        std::vector<std::vector<cv::Point> > closed, open;
        for (const auto &[points, is_closed]: shape.flattened()) {
            auto &outline = (is_closed ? closed : open).emplace_back();
            outline.reserve(points.size());
            for (const auto &point: points) outline.push_back(pixel(point));
        }
        if (fill.visible())
            translucent(*impl, opacity_of(fill), [&](cv::Mat &target) {
                // Open outlines are filled as if closed, as SVG and PDF fill them.
                auto filled = closed;
                for (const auto &outline: open)
                    if (outline.size() > 2) filled.push_back(outline);
                if (!filled.empty()) fill_outlines(target, filled, fill);
            });
        if (stroke.visible())
            translucent(*impl, stroke.colour().alpha(), [&](cv::Mat &target) {
                cv::polylines(target, closed, true, cvcolor(stroke.colour(), channels()), thickness(stroke.width()), cv::LINE_AA);
                cv::polylines(target, open, false, cvcolor(stroke.colour(), channels()), thickness(stroke.width()), cv::LINE_AA);
            });
    }

    void picture::push_clip(const path &shape) {
        // Each outline filled on its own, so outlines that overlap add up (as the nonzero rule
        // does), and within the clip already pushed. An empty image keeps an empty mask, so the
        // pushes and pops still pair up.
        cv::Mat mask;
        if (!empty()) {
            mask = cv::Mat::zeros(impl->image_mat.size(), CV_8UC1);
            for (const auto &outline: shape.flattened()) {
                if (outline.points.size() < 3) continue;
                std::vector<cv::Point> corners;
                corners.reserve(outline.points.size());
                for (const auto &point: outline.points) corners.push_back(pixel(point));
                cv::fillPoly(mask, std::vector<std::vector<cv::Point> >{corners}, cv::Scalar{255}, cv::LINE_AA);
            }
            if (!impl->clips.empty() && impl->clips.back().size() == mask.size()) mask = cv::min(mask, impl->clips.back());
        }
        impl->clips.push_back(mask);
    }

    void picture::pop_clip() {
        if (!impl->clips.empty()) impl->clips.pop_back();
    }

    double picture::measure_width(const sc::graphics::text &sample) {
        if (const auto face = outline_face(sample.font)) return face->width(sample.content, sample.font.size);
        return hershey{sample.font}.size(sample.content).width;
    }

    double picture::measure_x_height(const graphics::font &font) {
        if (const auto face = outline_face(font)) return face->x_height(font.size);
        // getTextSize() gives every text the font's full height, so it can't measure an x; Hershey
        // lowercase is two thirds of the capitals (14 of 21 font units).
        return measure_cap_height(font) * 2 / 3;
    }

    double picture::measure_cap_height(const graphics::font &font) {
        if (const auto face = outline_face(font)) return face->cap_height(font.size);
        return hershey{font}.size("H").height;
    }

    void picture::generate_blob(const double scale, const double mean, const bool swap_rb) const {
        const cv::Scalar scalar_mean{mean, mean, mean};
        cv::dnn::blobFromImage(impl->image_mat, impl->blob_mat, scale, cvsize(size_), scalar_mean, swap_rb, false);
        impl->blob_shape.clear();
        impl->blob_shape.reserve(impl->blob_mat.dims);
        for (int i = 0; i < impl->blob_mat.dims; ++i) impl->blob_shape.push_back(impl->blob_mat.size[i]);
        impl->blob_data = {impl->blob_mat.ptr<float>(), impl->blob_mat.total()};
    }

    namespace {
        void require_blob(const impl::internals &in) {
            if (in.blob_mat.empty()) throw std::runtime_error{"Blob not generated"};
        }
    }

    float *picture::blob() const {
        require_blob(*impl);
        return impl->blob_data.data();
    }

    size_t picture::blob_size() const {
        require_blob(*impl);
        return impl->blob_data.size();
    }

    const int64_t *picture::blob_shape() const {
        require_blob(*impl);
        return impl->blob_shape.data();
    }

    size_t picture::blob_shape_size() const {
        require_blob(*impl);
        return impl->blob_shape.size();
    }

    picture picture::warp(const std::array<point, 5> &map_from, const std::array<point, 5> &map_to, size_i to_size) const {
        std::vector<cv::Point2f> src;
        std::vector<cv::Point2f> dst;
        src.reserve(5);
        dst.reserve(5);
        for (const auto &p: map_from) src.emplace_back(p.x(), p.y());
        for (const auto &p: map_to) dst.emplace_back(p.x(), p.y());

        const cv::Mat M = cv::estimateAffinePartial2D(src, dst, cv::noArray(), cv::LMEDS);
        cv::Mat warped;
        cv::warpAffine(impl->image_mat, warped, M, cvsize(to_size));
        picture copy(*this);
        copy.impl->image_mat = warped;
        copy.image_changed();
        return {copy};
    }

    void picture::crop_to(const rect_i &area) {
        impl->image_mat = impl->image_mat(cv::Rect(area.left(), area.top(), area.width(), area.height()));
        image_changed();
    }

    picture picture::crop(const rect_i &area) const {
        picture new_image{*this};
        new_image.crop_to(area);
        return new_image;
    }

    void picture::rotate(int degrees) {
        while (degrees < 0) degrees += 360;
        degrees %= 360;
        if (degrees == 90) cv::rotate(impl->image_mat, impl->image_mat, cv::ROTATE_90_CLOCKWISE);
        else if (degrees == 270) cv::rotate(impl->image_mat, impl->image_mat, cv::ROTATE_90_COUNTERCLOCKWISE);
        else if (degrees == 180) cv::rotate(impl->image_mat, impl->image_mat, cv::ROTATE_180);
        image_changed();
    }

    void picture::crop() {
        impl->image_mat = impl->image_mat(
            cv::Rect(impl->padding.width(), impl->padding.height(),
                     size_.width() - 2 * impl->padding.width(), size_.height() - 2 * impl->padding.height()
            )
        );
        image_changed();
    }

    int picture::snap_to_stride(const int value, const int stride) {
        return (value + stride - 1) / stride * stride;
    }

    size_i picture::get_snap_size(int stride, const std::vector<size_i> &valid) {
        size_i best{size_};
        if (!valid.empty()) {
            best = valid.back();
            int bestScore = std::numeric_limits<int>::max();
            for (const auto &candidate: valid) {
                if (candidate.width() < size_.width()) continue;
                if (candidate.height() < size_.height()) continue;
                const int score = std::abs(candidate.width() - size_.width()) + std::abs(
                                      candidate.height() - size_.height());
                if (score < bestScore) {
                    bestScore = score;
                    best = candidate;
                }
            }
        }
        if (stride) {
            best.width(snap_to_stride(best.width(), stride));
            best.height(snap_to_stride(best.height(), stride));
        }
        return best;
    }

    void picture::snap_to_size(int stride, const std::vector<size_i> &valid) {
        auto new_size = get_snap_size(stride, valid);
        const float scale = std::min((float) new_size.width() / (float) size_.width(),
                                     (float) new_size.height() / (float) size_.height());
        const cv::Size resizedSize(cvRound((float) size_.width() * scale),
                                   cvRound((float) size_.height() * scale));
        impl->padding = {(new_size.width() - resizedSize.width) / 2, (new_size.height() - resizedSize.height) / 2};

        cv::resize(impl->image_mat, impl->image_mat, resizedSize, 0, 0, cv::INTER_LINEAR);
        cv::Mat canvas(new_size.height(), new_size.width(), CV_8UC3, cv::Scalar(114, 114, 114));
        cv::Rect roi(impl->padding.width(), impl->padding.height(), resizedSize.width, resizedSize.height);
        impl->image_mat.copyTo(canvas(roi));
        canvas.copyTo(impl->image_mat);
        auto keep_padding = impl->padding;
        image_changed();
        impl->padding = keep_padding;
    }

    void picture::mask(double threshold) {
        cv::threshold(impl->image_mat, impl->image_mat, threshold, 255, cv::THRESH_BINARY);
        impl->image_mat.convertTo(impl->image_mat, CV_8U);
    }
} // sc

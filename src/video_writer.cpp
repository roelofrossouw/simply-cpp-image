#include <sc/image/video_writer.h>
#include "internals.h"

#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>
#include <opencv2/videoio/registry.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace sc::image {
    namespace impl {
        struct video_writer_internals {
            std::filesystem::path file;    // where the video goes on close()
            std::filesystem::path partial; // where it's written until then
            size_i size;
            double fps = 0;
            std::size_t frames = 0;
            int unwinding = 0; // std::uncaught_exceptions() when it was made
            cv::VideoWriter writer;
            bool closed = false;

            void discard() noexcept {
                writer.release();
                std::error_code ignored;
                std::filesystem::remove(partial, ignored);
                closed = true;
            }
        };

        namespace {
            // MP4 boxes: a 32-bit big-endian size (1: a 64-bit one follows the type; 0: to the end of
            // the file), a four-letter type, then the box's contents.
            struct box {
                std::string type;
                std::uint64_t offset = 0; // of the box's first byte
                std::uint64_t size = 0;   // the whole box, header included
                std::uint64_t header = 8; // 8, or 16 with a 64-bit size
            };

            std::uint32_t read32(const unsigned char *p) {
                return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | std::uint32_t{p[3]};
            }

            std::uint64_t read64(const unsigned char *p) {
                return std::uint64_t{read32(p)} << 32 | read32(p + 4);
            }

            void write32(unsigned char *p, const std::uint32_t v) {
                p[0] = static_cast<unsigned char>(v >> 24);
                p[1] = static_cast<unsigned char>(v >> 16);
                p[2] = static_cast<unsigned char>(v >> 8);
                p[3] = static_cast<unsigned char>(v);
            }

            void write64(unsigned char *p, const std::uint64_t v) {
                write32(p, static_cast<std::uint32_t>(v >> 32));
                write32(p + 4, static_cast<std::uint32_t>(v));
            }

            [[noreturn]] void damaged(const std::filesystem::path &file, const std::string &why) {
                throw std::runtime_error("sc::image::video_writer::fast_start: " + file.string() + " " + why);
            }

            // The boxes at the top of a file, in order.
            std::vector<box> top_boxes(std::ifstream &in, const std::uint64_t length, const std::filesystem::path &file) {
                std::vector<box> boxes;
                std::uint64_t at = 0;
                while (at < length) {
                    if (length - at < 8) damaged(file, "ends inside a box header");
                    unsigned char head[16];
                    in.seekg(static_cast<std::streamoff>(at));
                    in.read(reinterpret_cast<char *>(head), 8);
                    if (!in) damaged(file, "can't be read");
                    box b{std::string(reinterpret_cast<const char *>(head + 4), 4), at, read32(head), 8};
                    if (b.size == 1) {
                        in.read(reinterpret_cast<char *>(head + 8), 8);
                        if (!in) damaged(file, "can't be read");
                        b.size = read64(head + 8);
                        b.header = 16;
                    } else if (b.size == 0) b.size = length - at;
                    if (b.size < b.header || b.size > length - at) damaged(file, "isn't an MP4 file, or is damaged (box '" + b.type + "')");
                    boxes.push_back(b);
                    at += b.size;
                }
                return boxes;
            }

            // Adds shift to every chunk offset (stco, co64) under the boxes in data[from, to) that were at or
            // after moved_from and before moved_to. False when a 32-bit offset would overflow.
            bool shift_offsets(std::vector<unsigned char> &data, std::size_t from, const std::size_t to, const std::uint64_t moved_from,
                               const std::uint64_t moved_to, const std::uint64_t shift, const std::filesystem::path &file) {
                while (from + 8 <= to) {
                    std::uint64_t size = read32(&data[from]);
                    std::size_t header = 8;
                    const std::string type(reinterpret_cast<const char *>(&data[from + 4]), 4);
                    if (size == 1) {
                        if (from + 16 > to) damaged(file, "has a damaged index");
                        size = read64(&data[from + 8]);
                        header = 16;
                    } else if (size == 0) size = to - from;
                    if (size < header || size > to - from) damaged(file, "has a damaged index (box '" + type + "')");
                    const std::size_t body = from + header, end = from + static_cast<std::size_t>(size);
                    if (type == "trak" || type == "mdia" || type == "minf" || type == "stbl") {
                        if (!shift_offsets(data, body, end, moved_from, moved_to, shift, file)) return false;
                    } else if (type == "stco" || type == "co64") {
                        const std::size_t width = type == "stco" ? 4 : 8;
                        if (body + 8 > end) damaged(file, "has a damaged index (" + type + ")");
                        const std::uint64_t count = read32(&data[body + 4]);
                        if (count > (end - body - 8) / width) damaged(file, "has a damaged index (" + type + ")");
                        for (std::size_t i = 0; i < count; ++i) {
                            unsigned char *entry = &data[body + 8 + i * width];
                            const std::uint64_t offset = width == 4 ? read32(entry) : read64(entry);
                            if (offset < moved_from || offset >= moved_to) continue;
                            const std::uint64_t moved = offset + shift;
                            if (width == 4) {
                                if (moved > std::numeric_limits<std::uint32_t>::max()) return false;
                                write32(entry, static_cast<std::uint32_t>(moved));
                            } else write64(entry, moved);
                        }
                    }
                    from = end;
                }
                return true;
            }

            void copy_range(std::ifstream &in, std::ofstream &out, const std::uint64_t from, std::uint64_t count) {
                std::vector<char> buffer(std::size_t{1} << 20);
                in.seekg(static_cast<std::streamoff>(from));
                while (count > 0) {
                    const auto chunk = static_cast<std::streamsize>(std::min<std::uint64_t>(count, buffer.size()));
                    in.read(buffer.data(), chunk);
                    if (in.gcount() != chunk) throw std::runtime_error("sc::image::video_writer::fast_start: read failed");
                    out.write(buffer.data(), chunk);
                    count -= static_cast<std::uint64_t>(chunk);
                }
            }
        }
    }

    bool video_writer::fast_start(const std::filesystem::path &file) {
        std::ifstream in{file, std::ios::binary};
        if (!in) throw std::runtime_error("sc::image::video_writer::fast_start: can't open " + file.string());
        const std::uint64_t length = std::filesystem::file_size(file);
        const auto boxes = impl::top_boxes(in, length, file);
        const auto moov = std::ranges::find(boxes, std::string("moov"), &impl::box::type);
        const auto mdat = std::ranges::find(boxes, std::string("mdat"), &impl::box::type);
        if (moov == boxes.end() || mdat == boxes.end()) impl::damaged(file, "has no " + std::string(moov == boxes.end() ? "index (moov)" : "media data (mdat)"));
        if (moov->offset < mdat->offset) return false;
        if (moov->size > (std::uint64_t{1} << 30)) impl::damaged(file, "has an index over 1 GiB");

        // The index is read, the offsets of the data it's moved in front of shifted by its size, and the file
        // written again: what came before the first media data, the index, then the rest without it.
        std::vector<unsigned char> index(static_cast<std::size_t>(moov->size));
        in.seekg(static_cast<std::streamoff>(moov->offset));
        in.read(reinterpret_cast<char *>(index.data()), static_cast<std::streamsize>(index.size()));
        if (!in) impl::damaged(file, "can't be read");
        if (!impl::shift_offsets(index, static_cast<std::size_t>(moov->header), index.size(), mdat->offset, moov->offset, moov->size, file))
            return false; // a 32-bit offset would overflow: left as it is

        const auto moved = file.string() + ".faststart";
        try {
            std::ofstream out{moved, std::ios::binary | std::ios::trunc};
            if (!out) throw std::runtime_error("sc::image::video_writer::fast_start: can't write " + moved);
            impl::copy_range(in, out, 0, mdat->offset);
            out.write(reinterpret_cast<const char *>(index.data()), static_cast<std::streamsize>(index.size()));
            impl::copy_range(in, out, mdat->offset, moov->offset - mdat->offset);
            impl::copy_range(in, out, moov->offset + moov->size, length - moov->offset - moov->size);
            out.close();
            if (!out) throw std::runtime_error("sc::image::video_writer::fast_start: can't write " + moved);
            in.close();
            std::filesystem::rename(moved, file);
        } catch (...) {
            std::error_code ignored;
            std::filesystem::remove(moved, ignored);
            throw;
        }
        return true;
    }

    video_writer::video_writer(const std::filesystem::path &file, const size_i size, const double fps)
        : impl(std::make_unique<impl::video_writer_internals>()) {
        if (size.width() <= 0 || size.height() <= 0 || size.width() % 2 || size.height() % 2)
            throw std::invalid_argument("sc::image::video_writer: the size must be even and above 0, not " + std::to_string(size.width()) + "x" +
                                        std::to_string(size.height()));
        if (!std::isfinite(fps) || fps <= 0) throw std::invalid_argument("sc::image::video_writer: fps must be above 0");
        if (!cv::videoio_registry::hasBackend(cv::CAP_FFMPEG))
            throw std::runtime_error("sc::image::video_writer: OpenCV was built without FFmpeg, which writes H.264");
        impl->file = file;
        impl->partial = file.string() + ".partial.mp4"; // FFmpeg picks the container by the extension
        impl->size = size;
        impl->fps = fps;
        impl->unwinding = std::uncaught_exceptions();
        if (!impl->writer.open(impl->partial.string(), cv::CAP_FFMPEG, cv::VideoWriter::fourcc('a', 'v', 'c', '1'), fps, cv::Size{size.width(), size.height()}, true) ||
            !impl->writer.isOpened()) {
            impl->discard();
            throw std::runtime_error("sc::image::video_writer: can't write H.264 to " + impl->partial.string() + " (FFmpeg without an H.264 encoder?)");
        }
    }

    video_writer::~video_writer() {
        if (!impl || impl->closed) return;
        // Destroyed by an exception (a failed or stopped write): the partial video is thrown away,
        // not finished under the real name.
        if (std::uncaught_exceptions() > impl->unwinding) {
            impl->discard();
            return;
        }
        try {
            close();
        } catch (...) {
            impl->discard();
        }
    }

    video_writer::video_writer(video_writer &&) noexcept = default;

    video_writer &video_writer::operator=(video_writer &&other) noexcept {
        if (this != &other) {
            if (impl && !impl->closed) {
                try {
                    close();
                } catch (...) {
                    impl->discard();
                }
            }
            impl = std::move(other.impl);
        }
        return *this;
    }

    void video_writer::write(const picture &frame) {
        if (impl->closed) throw std::logic_error("sc::image::video_writer: write() after close()");
        if (frame.size() != impl->size)
            throw std::invalid_argument("sc::image::video_writer: a " + std::to_string(frame.size().width()) + "x" + std::to_string(frame.size().height()) +
                                        " frame for a " + std::to_string(impl->size.width()) + "x" + std::to_string(impl->size.height()) + " video");
        const cv::Mat &mat = frame.impl->image_mat;
        if (mat.channels() == 3) impl->writer.write(mat);
        else {
            cv::Mat bgr;
            cv::cvtColor(mat, bgr, mat.channels() == 1 ? cv::COLOR_GRAY2BGR : cv::COLOR_BGRA2BGR);
            impl->writer.write(bgr);
        }
        ++impl->frames;
    }

    void video_writer::close() {
        if (impl->closed) return;
        impl->writer.release();
        try {
            if (impl->frames == 0) throw std::runtime_error("sc::image::video_writer: no frames were written to " + impl->file.string());
            fast_start(impl->partial);
            std::filesystem::rename(impl->partial, impl->file);
        } catch (...) {
            impl->discard();
            throw;
        }
        impl->closed = true;
    }

    size_i video_writer::size() const {
        return impl->size;
    }

    double video_writer::fps() const {
        return impl->fps;
    }

    std::size_t video_writer::frames() const {
        return impl->frames;
    }
}

#include <sc/image/video_tiler.h>
#include <sc/image/video.h>
#include <sc/image/video_writer.h>
#include "internals.h"

#include <sc/graphics/font.h>
#include <sc/graphics/text.h>

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <regex>
#include <stdexcept>
#include <utility>

namespace sc::image {
    namespace {
        using std::chrono::milliseconds;

        std::uint64_t read_be(const unsigned char *p, const int bytes) {
            std::uint64_t v = 0;
            for (int i = 0; i < bytes; ++i) v = v << 8 | p[i];
            return v;
        }

        // A box's type, where its contents start and where it ends, read at offset; nothing past limit.
        struct box {
            std::string type;
            std::uint64_t body = 0, end = 0;
        };

        std::optional<box> read_box(std::ifstream &in, const std::uint64_t offset, const std::uint64_t limit) {
            if (limit < offset || limit - offset < 8) return std::nullopt;
            unsigned char head[16];
            in.clear();
            in.seekg(static_cast<std::streamoff>(offset));
            if (!in.read(reinterpret_cast<char *>(head), 8)) return std::nullopt;
            std::uint64_t size = read_be(head, 4), header = 8;
            if (size == 1) {
                if (!in.read(reinterpret_cast<char *>(head + 8), 8)) return std::nullopt;
                size = read_be(head + 8, 8);
                header = 16;
            } else if (size == 0) size = limit - offset;
            if (size < header || size > limit - offset) return std::nullopt;
            return box{std::string(reinterpret_cast<const char *>(head + 4), 4), offset + header, offset + size};
        }

        std::optional<box> find_box(std::ifstream &in, std::uint64_t from, const std::uint64_t to, const std::string &type) {
            while (const auto b = read_box(in, from, to)) {
                if (b->type == type) return b;
                from = b->end;
            }
            return std::nullopt;
        }

        // A date and time from its parts, when they make one.
        std::optional<video_tiler::time_point> make_time(const int year, const unsigned month, const unsigned day, const int hour, const int minute, const int second) {
            const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
            if (!date.ok() || year < 1990 || year > 2200 || hour > 23 || minute > 59 || second > 59) return std::nullopt;
            return std::chrono::sys_days{date} + std::chrono::hours{hour} + std::chrono::minutes{minute} + std::chrono::seconds{second};
        }

        std::string two(const long long v) {
            return (v < 10 ? "0" : "") + std::to_string(v);
        }

        // 2026-12-09 10:30:15
        std::string show(const video_tiler::time_point t) {
            const auto day = std::chrono::floor<std::chrono::days>(t);
            const std::chrono::year_month_day date{day};
            const std::chrono::hh_mm_ss clock{std::chrono::floor<std::chrono::seconds>(t - day)};
            return std::to_string(static_cast<int>(date.year())) + "-" + two(static_cast<unsigned>(date.month())) + "-" + two(static_cast<unsigned>(date.day())) +
                   " " + two(clock.hours().count()) + ":" + two(clock.minutes().count()) + ":" + two(clock.seconds().count());
        }

        // Stretches of time, sorted and joined where they touch or overlap.
        std::vector<std::pair<video_tiler::time_point, video_tiler::time_point>> joined(std::vector<std::pair<video_tiler::time_point, video_tiler::time_point>> spans) {
            std::ranges::sort(spans);
            std::vector<std::pair<video_tiler::time_point, video_tiler::time_point>> out;
            for (const auto &span : spans) {
                if (!out.empty() && span.first <= out.back().second) out.back().second = std::max(out.back().second, span.second);
                else out.push_back(span);
            }
            return out;
        }
    }

    video_tiler::video_tiler(options settings) : settings(settings) {
        if (settings.fps < 0 || !std::isfinite(settings.fps)) throw std::invalid_argument("sc::image::video_tiler: fps must be 0 or above");
        if (settings.columns < 0) throw std::invalid_argument("sc::image::video_tiler: columns must be 0 or above");
        if (settings.cell.width() < 0 || settings.cell.height() < 0 || (settings.cell.width() == 0) != (settings.cell.height() == 0))
            throw std::invalid_argument("sc::image::video_tiler: give the cell's width and height, or neither");
    }

    std::optional<video_tiler::time_point> video_tiler::start_in_name(const std::string &name) {
        // Four-digit years first (20261209_103015, 2026_1209_103015, 2026-12-09 10.30.15), then two
        // (261209-103015), each with its own digits only, not inside a longer number.
        static const std::regex long_year{R"((?:^|\D)(\d{4})[-_.]?(\d{2})[-_.]?(\d{2})[-_. T]?(\d{2})[-_.:]?(\d{2})[-_.:]?(\d{2})(?=\D|$))"};
        static const std::regex short_year{R"((?:^|\D)(\d{2})[-_.]?(\d{2})[-_.]?(\d{2})[-_. T]?(\d{2})[-_.:]?(\d{2})[-_.:]?(\d{2})(?=\D|$))"};
        for (const auto *pattern : {&long_year, &short_year}) {
            for (auto it = std::sregex_iterator(name.begin(), name.end(), *pattern); it != std::sregex_iterator(); ++it) {
                const auto &m = *it;
                int year = std::stoi(m[1].str());
                if (pattern == &short_year) year += 2000;
                if (const auto t = make_time(year, static_cast<unsigned>(std::stoi(m[2].str())), static_cast<unsigned>(std::stoi(m[3].str())), std::stoi(m[4].str()),
                                             std::stoi(m[5].str()), std::stoi(m[6].str())))
                    return t;
            }
        }
        return std::nullopt;
    }

    std::optional<video_tiler::time_point> video_tiler::start_in_mp4(const std::filesystem::path &file) {
        std::error_code error;
        const auto length = std::filesystem::file_size(file, error);
        if (error) return std::nullopt;
        std::ifstream in{file, std::ios::binary};
        if (!in) return std::nullopt;
        const auto moov = find_box(in, 0, length, "moov");
        if (!moov) return std::nullopt;
        const auto mvhd = find_box(in, moov->body, moov->end, "mvhd");
        if (!mvhd || mvhd->end - mvhd->body < 12) return std::nullopt;
        unsigned char head[12];
        in.clear();
        in.seekg(static_cast<std::streamoff>(mvhd->body));
        if (!in.read(reinterpret_cast<char *>(head), 12)) return std::nullopt;
        // Seconds since 1904-01-01, after a version byte and three of flags: 32 bits in version 0, 64 in 1.
        const std::uint64_t since_1904 = head[0] == 1 ? read_be(head + 4, 8) : read_be(head + 4, 4);
        constexpr std::uint64_t to_1970 = 2082844800;
        if (since_1904 <= to_1970) return std::nullopt; // unset (0), or before 1970
        const auto t = time_point{std::chrono::seconds{static_cast<long long>(since_1904 - to_1970)}};
        if (t < std::chrono::sys_days{std::chrono::year{1990} / 1 / 1}) return std::nullopt;
        return t;
    }

    std::optional<video_tiler::time_point> video_tiler::start_of(const std::filesystem::path &file) {
        if (const auto t = start_in_name(file.filename().string())) return t;
        return start_in_mp4(file);
    }

    video_tiler &video_tiler::add(const std::filesystem::path &file, const std::string &camera, std::optional<time_point> start) {
        if (!start) start = start_of(file);
        if (!start) throw std::runtime_error("sc::image::video_tiler: no start time in " + file.string() + "'s name or the file itself: give it");
        video in{file}; // throws when it isn't a video
        clip c{file, 0, *start, in.duration(), in.size(), in.fps()};
        if (c.length <= milliseconds{0}) {
            // No frame rate or count declared: as long as its frames last.
            while (const auto frame = in.next()) c.length = frame->time + milliseconds{in.fps() > 0 ? std::llround(1000 / in.fps()) : 40};
        }
        if (c.length <= milliseconds{0} || c.size.width() <= 0 || c.size.height() <= 0)
            throw std::runtime_error("sc::image::video_tiler: " + file.string() + " has no frames");
        const std::string name = camera.empty() ? file.stem().string() : camera;
        const auto known = std::ranges::find(names, name);
        c.camera = static_cast<std::size_t>(known - names.begin());
        if (known == names.end()) names.push_back(name);
        clips.push_back(std::move(c));
        return *this;
    }

    std::vector<std::string> video_tiler::cameras() const {
        return names;
    }

    video_tiler::time_point video_tiler::start() const {
        if (clips.empty()) throw std::logic_error("sc::image::video_tiler: no videos added");
        return std::ranges::min(clips, {}, &clip::start).start;
    }

    video_tiler::time_point video_tiler::end() const {
        if (clips.empty()) throw std::logic_error("sc::image::video_tiler: no videos added");
        time_point last = clips.front().start + clips.front().length;
        for (const auto &c : clips) last = std::max(last, c.start + c.length);
        return last;
    }

    video_tiler::result video_tiler::write(const std::filesystem::path &file, const progress &report) const {
        if (clips.empty()) throw std::logic_error("sc::image::video_tiler: no videos added");

        // The grid and its cells.
        const int count = static_cast<int>(names.size());
        const int columns = settings.columns > 0 ? std::min(settings.columns, count) : static_cast<int>(std::ceil(std::sqrt(count)));
        const int rows = (count + columns - 1) / columns;
        size_i cell = settings.cell;
        if (cell.width() == 0) {
            const auto &largest = std::ranges::max(clips, {}, [](const clip &c) { return static_cast<long long>(c.size.width()) * c.size.height(); });
            const int width = std::min(largest.size.width(), 1920 / columns);
            cell = {width, static_cast<int>(std::lround(static_cast<double>(width) * largest.size.height() / largest.size.width()))};
        }
        cell = {std::max(2, cell.width() / 2 * 2), std::max(2, cell.height() / 2 * 2)};
        const size_i size{cell.width() * columns, cell.height() * rows};

        double fps = settings.fps;
        if (fps <= 0) {
            for (const auto &c : clips) fps = std::max(fps, c.fps);
            fps = fps > 0 ? std::min(fps, 30.0) : 15.0;
        }

        // What's played: everything from the first start to the last end, or only the stretches some camera
        // has video for.
        std::vector<std::pair<time_point, time_point>> spans;
        if (settings.skip_idle) {
            for (const auto &c : clips) spans.emplace_back(c.start, c.start + c.length);
            spans = joined(std::move(spans));
        } else spans.emplace_back(start(), end());
        milliseconds total{0};
        for (const auto &[from, to] : spans) total += to - from;

        // Each camera's files in order, and the one it's playing.
        struct camera {
            std::vector<const clip *> files;
            std::size_t at = 0;        // the file playing (files.size() before the first)
            std::optional<video> reader;
            std::optional<video::frame> shown, ahead;
        };
        std::vector<camera> cameras(names.size());
        for (const auto &c : clips) cameras[c.camera].files.push_back(&c);
        for (auto &cam : cameras) {
            std::ranges::stable_sort(cam.files, {}, &clip::start);
            cam.at = cam.files.size();
        }

        // The frame a camera shows at t, and when it was recorded; nothing when no file of its covers t.
        const auto frame_at = [](camera &cam, const time_point t) -> std::pair<const video::frame *, time_point> {
            // The last file started by t that still runs then (times only go forward).
            std::size_t pick = cam.files.size();
            for (std::size_t i = 0; i < cam.files.size() && cam.files[i]->start <= t; ++i)
                if (t < cam.files[i]->start + cam.files[i]->length) pick = i;
            if (pick == cam.files.size()) return {nullptr, {}};
            const clip &playing = *cam.files[pick];
            if (pick != cam.at) {
                cam.at = pick;
                cam.reader.emplace(playing.file);
                cam.shown.reset();
                cam.ahead = cam.reader->next();
            }
            while (cam.ahead && playing.start + cam.ahead->time <= t) {
                cam.shown = std::move(cam.ahead);
                cam.ahead = cam.reader->next();
            }
            const auto &frame = cam.shown ? cam.shown : cam.ahead; // before its first frame: that frame
            if (!frame) return {nullptr, {}};
            return {&*frame, playing.start + frame->time};
        };

        const double label_size = std::max(10.0, cell.height() / 22.0);
        const auto bold = sc::graphics::font::bold("sans-serif", label_size);
        const sc::graphics::font plain{"sans-serif", label_size};
        // The camera's name over the time shown, white on a darkened box so they read on any picture.
        const auto label = [&](picture &on, const int x, const int y, const std::string &name, const std::string &when) {
            const double left = x + label_size * 0.6, line = label_size * 1.3;
            const sc::graphics::text top{name, {left, y + line}, bold}, bottom{when, {left, y + 2 * line}, plain};
            const double width = std::max(on.text_width(top), on.text_width(bottom));
            cv::Mat &canvas = on.impl->image_mat;
            const cv::Rect box = cv::Rect{x, y, static_cast<int>(std::ceil(width + 1.2 * label_size)), static_cast<int>(std::ceil(2.5 * line))} &
                                 cv::Rect{x, y, cell.width(), cell.height()};
            cv::Mat under = canvas(box);
            under.convertTo(under, -1, 0.4);
            on.draw(top, sc::color::White);
            on.draw(bottom, sc::color::White);
        };

        video_writer out{file, size, fps};
        result made{size, 0, milliseconds{0}, spans.front().first, spans.back().second};
        milliseconds done{0};
        std::size_t since_report = 0;
        const auto report_every = static_cast<std::size_t>(std::max(1.0, fps * 10)); // footage seconds
        for (const auto &[from, to] : spans) {
            for (std::size_t n = 0;; ++n) {
                const time_point t = from + milliseconds{std::llround(static_cast<double>(n) * 1000.0 / fps)};
                if (t >= to) break;
                picture frame{size, sc::color::Black};
                cv::Mat &canvas = frame.impl->image_mat;
                for (std::size_t i = 0; i < cameras.size(); ++i) {
                    const int x = static_cast<int>(i) % columns * cell.width(), y = static_cast<int>(i) / columns * cell.height();
                    const auto [shown, when] = frame_at(cameras[i], t);
                    if (shown) {
                        // Scaled to fit its cell, centred.
                        const cv::Mat &source = shown->picture.impl->image_mat;
                        const double scale = std::min(static_cast<double>(cell.width()) / source.cols, static_cast<double>(cell.height()) / source.rows);
                        const int w = std::clamp(static_cast<int>(std::lround(source.cols * scale)), 1, cell.width());
                        const int h = std::clamp(static_cast<int>(std::lround(source.rows * scale)), 1, cell.height());
                        cv::Mat target = canvas(cv::Rect{x + (cell.width() - w) / 2, y + (cell.height() - h) / 2, w, h});
                        cv::Mat bgr;
                        const cv::Mat *colour = &source;
                        if (source.channels() != 3) {
                            cv::cvtColor(source, bgr, source.channels() == 1 ? cv::COLOR_GRAY2BGR : cv::COLOR_BGRA2BGR);
                            colour = &bgr;
                        }
                        cv::resize(*colour, target, target.size(), 0, 0, scale < 1 ? cv::INTER_AREA : cv::INTER_LINEAR);
                    }
                    if (settings.labels) label(frame, x, y, names[i], shown ? show(when) : "no video");
                }
                out.write(frame);
                ++made.frames;
                if (report && ++since_report >= report_every) {
                    since_report = 0;
                    report(done + (t - from), total);
                }
            }
            done += to - from;
        }
        if (report) report(total, total); // before the file is finished: a report that throws leaves nothing
        out.close();
        made.length = milliseconds{std::llround(static_cast<double>(made.frames) * 1000.0 / fps)};
        return made;
    }
}

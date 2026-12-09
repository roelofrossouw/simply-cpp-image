#pragma once

#include <sc/image/opencv.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace sc::image {
    /// Several cameras' videos (a vehicle's dashcams: front, rear, cabin) tiled into one video, side by
    /// side in a grid, lined up by when each was recorded, so what every camera saw at the same moment
    /// plays together. Each camera may be many files (dashcams record a minute or three a file): files
    /// with the same camera name share a cell, one after the other. Each cell is labelled with its
    /// camera's name and the time it shows; a camera with no video at a moment shows black ("no
    /// video"), and moments when no camera has video are skipped unless skip_idle is off. The result
    /// is written by sc::image::video_writer: H.264 MP4, no sound, playable in a browser.
    ///
    ///     sc::image::video_tiler tiler;
    ///     tiler.add("20261209_103000_F.mp4", "Front"); // start time from the file name
    ///     tiler.add("20261209_103000_R.mp4", "Rear");
    ///     tiler.add("cabin.mp4", "Cabin", start);       // or given
    ///     tiler.write("tiled.mp4");
    ///
    /// Times are wall-clock times as the camera wrote them, without a time zone: a file name's time
    /// and an MP4's own creation time are taken as written. Give start times when the cameras' clocks
    /// or time zones differ.
    class video_tiler {
    public:
        using time_point = std::chrono::sys_time<std::chrono::milliseconds>;

        /// How the tiled video looks.
        struct options {
            /// Frames a second: 0 for the fastest input's, at most 30.
            double fps = 0;
            /// Each camera's cell, its video scaled to fit and centred: {0, 0} for the largest
            /// input's shape, with the grid at most 1920 pixels wide. Rounded down to even sizes.
            size_i cell{0, 0};
            /// Cells across: 0 for a grid as square as the cameras allow (2 cameras side by side,
            /// 3 or 4 in two rows, ...).
            int columns = 0;
            /// The camera's name and the time it shows, in each cell's top left.
            bool labels = true;
            /// Skips moments when no camera has video (a parked vehicle's hours), not filled with black.
            bool skip_idle = true;
        };

        /// What write() made.
        struct result {
            size_i size;                       // the video's
            std::size_t frames = 0;            // how many it has
            std::chrono::milliseconds length{}; // how long it plays
            time_point start, end;             // the first moment it shows, and the end of the last
        };

        /// Called now and then while writing: how much of the footage is done, of all of it.
        using progress = std::function<void(std::chrono::milliseconds done, std::chrono::milliseconds total)>;

        video_tiler() = default;

        explicit video_tiler(options settings);

        /// Adds a file for camera (its file name's stem when empty). Its start time is start when
        /// given, otherwise start_of(file); throws std::runtime_error when there's none, or when the
        /// file can't be read as a video.
        video_tiler &add(const std::filesystem::path &file, const std::string &camera = {}, std::optional<time_point> start = {});

        /// The cameras, in the order they were first added (their cells' order: left to right, then
        /// down).
        [[nodiscard]] std::vector<std::string> cameras() const;

        /// The earliest start and the latest end of the files added; throws std::logic_error when
        /// none were.
        [[nodiscard]] time_point start() const;

        [[nodiscard]] time_point end() const;

        /// Writes the tiled video (an .mp4) and says what it made. Throws std::logic_error when no
        /// files were added, std::runtime_error when writing fails (nothing is left at file).
        result write(const std::filesystem::path &file, const progress &report = {}) const;

        /// When a video was recorded, as well as it can tell: a date and time in its file name
        /// (20261209_103015, 2026_1209_103015, 2026-12-09 10.30.15, 261209-103015 and the like,
        /// as dashcams name their files), else the MP4's own creation time, else nothing.
        [[nodiscard]] static std::optional<time_point> start_of(const std::filesystem::path &file);

        /// A date and time in a file name, as start_of() reads it, or nothing.
        [[nodiscard]] static std::optional<time_point> start_in_name(const std::string &name);

        /// An MP4 or MOV file's creation time (its movie header's), or nothing when it has none.
        [[nodiscard]] static std::optional<time_point> start_in_mp4(const std::filesystem::path &file);

    private:
        struct clip {
            std::filesystem::path file;
            std::size_t camera = 0;
            time_point start;
            std::chrono::milliseconds length{};
            size_i size;
            double fps = 0;
        };

        options settings;
        std::vector<std::string> names;
        std::vector<clip> clips;
    };
}

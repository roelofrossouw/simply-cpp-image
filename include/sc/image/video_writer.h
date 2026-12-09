#pragma once

#include <sc/image/opencv.h>

#include <cstddef>
#include <filesystem>
#include <memory>

namespace sc::image {
    namespace impl {
        struct video_writer_internals;
    }

    /// A video file written frame by frame: H.264 (High profile, 4:2:0) in MP4, no sound, with its
    /// index at the front ("fast start"), so a browser's <video> plays it while it downloads. Written
    /// by OpenCV's FFmpeg backend with x264's default quality, to a file next to the one asked for,
    /// which becomes it on close(): a half-written video is never left under the real name.
    ///
    ///     sc::image::video_writer out{"clip.mp4", {1280, 720}, 15};
    ///     for (const auto &picture : pictures) out.write(picture);
    ///     out.close();
    class video_writer {
    public:
        /// Starts the file; size's width and height must be even (H.264's 4:2:0 halves them) and fps
        /// above 0. Throws std::invalid_argument for those, std::runtime_error when the encoder can't
        /// be opened (OpenCV built without FFmpeg, or FFmpeg without an H.264 encoder).
        video_writer(const std::filesystem::path &file, size_i size, double fps);

        /// Closes the file if close() wasn't called, without throwing (a failure is lost: call close()).
        /// Destroyed while an exception unwinds (a write stopped part way), it throws the partial
        /// video away instead: nothing is left at the file's name.
        ~video_writer();

        video_writer(const video_writer &) = delete;

        video_writer &operator=(const video_writer &) = delete;

        video_writer(video_writer &&) noexcept;

        video_writer &operator=(video_writer &&) noexcept;

        /// Adds a frame: a picture of exactly size(), three-channel BGR or single-channel grey.
        /// Throws std::invalid_argument for another size, std::logic_error after close().
        void write(const picture &frame);

        /// Finishes the video: moves its index to the front and puts it in place. Throws
        /// std::runtime_error when that fails (the partial file is removed). Calling it again does
        /// nothing.
        void close();

        [[nodiscard]] size_i size() const;

        [[nodiscard]] double fps() const;

        /// Frames written so far.
        [[nodiscard]] std::size_t frames() const;

        /// Moves an MP4 (or MOV) file's index (its moov box) in front of its media data, in place, so it
        /// plays while it downloads; what ffmpeg's -movflags +faststart does. Returns false, changing
        /// nothing, when the index is already in front; throws std::runtime_error for a file that isn't
        /// MP4 or is damaged.
        static bool fast_start(const std::filesystem::path &file);

    private:
        std::unique_ptr<impl::video_writer_internals> impl;
    };
}

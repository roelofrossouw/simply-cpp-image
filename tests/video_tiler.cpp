#include <sc/image/image.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include <sc_test.h>

using namespace std::chrono_literals;

namespace {
    constexpr double rate = 10;

    // How bright a picture is at a point, 0 to 255.
    double brightness(const sc::image::picture &picture, const int x, const int y) {
        auto pixel = picture.cropped(sc::rect_i{x, y, 1, 1});
        pixel.generate_blob(1.0, 0, true);
        return pixel.blob()[0];
    }

    // A grey clip: frame n at grey(n).
    template<typename Grey>
    void clip(const std::filesystem::path &file, const int frames, Grey grey) {
        sc::image::video_writer out{file, {64, 48}, rate};
        for (int n = 0; n < frames; ++n) {
            const double level = grey(n) / 255.0;
            out.write(sc::image::picture{{64, 48}, sc::color{level, level, level}});
        }
        out.close();
    }

    std::string bytes_of(const std::filesystem::path &file) {
        std::ifstream in{file, std::ios::binary};
        return {std::istreambuf_iterator<char>(in), {}};
    }

    sc::image::video_tiler::time_point at(const int hour, const int minute, const int second) {
        return std::chrono::sys_days{std::chrono::year{2026} / 12 / 9} + std::chrono::hours{hour} + std::chrono::minutes{minute} + std::chrono::seconds{second};
    }
}

int main() {
    sc::image::log_level(sc::log_level::error);
    const auto scratch = std::filesystem::temp_directory_path() / "sc-image-video-tiler-test";
    std::filesystem::remove_all(scratch);
    std::filesystem::create_directories(scratch);

    // Front camera: 3 s from 10:30:00, then 1 s from 10:30:10. Rear: 2 s from 10:30:01.
    const auto front1 = scratch / "20261209_103000_F.mp4", front2 = scratch / "20261209_103010_F.mp4", rear = scratch / "20261209_103001_R.mp4";
    clip(front1, 30, [](const int n) { return 10 + n * 7; });
    clip(front2, 10, [](const int n) { return 100 + n * 10; });
    clip(rear, 20, [](const int n) { return 240 - n * 10; });

    SECTION("Written as H.264 MP4 with its index in front");
    {
        const auto data = bytes_of(front1);
        CHECK(data.find("moov") != std::string::npos);
        CHECK(data.find("moov") < data.find("mdat"));
        CHECK(data.find("avc1") != std::string::npos);
        CHECK(!std::filesystem::exists(front1.string() + ".partial.mp4"));
        CHECK(!sc::image::video_writer::fast_start(front1)); // already in front

        sc::image::video back{front1};
        CHECK_EQ(back.size(), sc::size_i(64, 48));
        CHECK_EQ(back.fps(), rate);
        int count = 0;
        while (const auto frame = back.next()) {
            CHECK_MSG(std::abs(brightness(frame->picture, 32, 24) - (10 + count * 7)) < 8, "frame " + std::to_string(count));
            ++count;
        }
        CHECK_EQ(count, 30);
    }

    SECTION("The writer's mistakes");
    {
        CHECK_THROWS_AS(sc::image::video_writer(scratch / "odd.mp4", {63, 48}, 10), std::invalid_argument);
        CHECK_THROWS_AS(sc::image::video_writer(scratch / "slow.mp4", {64, 48}, 0), std::invalid_argument);
        {
            sc::image::video_writer out{scratch / "wrong.mp4", {64, 48}, 10};
            CHECK_THROWS_AS(out.write(sc::image::picture{{32, 32}, sc::color::Black}), std::invalid_argument);
            CHECK_THROWS_AS(out.close(), std::runtime_error); // no frames
            CHECK_THROWS_AS(out.write(sc::image::picture{{64, 48}, sc::color::Black}), std::logic_error);
        }
        CHECK(!std::filesystem::exists(scratch / "wrong.mp4"));
        CHECK(!std::filesystem::exists(scratch / "wrong.mp4.partial.mp4"));
    }

    SECTION("Start times in file names");
    {
        using tiler = sc::image::video_tiler;
        CHECK(tiler::start_in_name("20261209_103015_F.MP4") == at(10, 30, 15));
        CHECK(tiler::start_in_name("2026_1209_103015_001F.MP4") == at(10, 30, 15));
        CHECK(tiler::start_in_name("NO20261209-103015-000123F.MP4") == at(10, 30, 15));
        CHECK(tiler::start_in_name("FILE261209-103015F.MP4") == at(10, 30, 15));
        CHECK(tiler::start_in_name("cam 2026-12-09 10.30.15.mp4") == at(10, 30, 15));
        CHECK(tiler::start_in_name("REC_20261209T103015.mov") == at(10, 30, 15));
        CHECK(!tiler::start_in_name("clip0001.mp4"));
        CHECK(!tiler::start_in_name("20261399_103015.mp4")); // no such month
    }

    SECTION("Start time from the MP4 itself");
    {
        // The movie header's creation time, set to 10:30:00 (seconds since 1904, version 0: after 4 bytes).
        const auto plain = scratch / "cabin.mp4";
        std::filesystem::copy_file(front2, plain);
        CHECK(!sc::image::video_tiler::start_in_mp4(plain)); // OpenCV leaves it 0
        auto data = bytes_of(plain);
        const auto mvhd = data.find("mvhd");
        CHECK(mvhd != std::string::npos);
        const auto seconds = static_cast<std::uint32_t>(std::chrono::floor<std::chrono::seconds>(at(10, 30, 0)).time_since_epoch().count() + 2082844800LL);
        for (int i = 0; i < 4; ++i) data[mvhd + 8 + i] = static_cast<char>(seconds >> (24 - 8 * i));
        std::ofstream{plain, std::ios::binary | std::ios::trunc} << data;
        CHECK(sc::image::video_tiler::start_in_mp4(plain) == at(10, 30, 0));
        CHECK(sc::image::video_tiler::start_of(plain) == at(10, 30, 0));
        CHECK(sc::image::video_tiler::start_of(front1) == at(10, 30, 0)); // the name's
    }

    SECTION("Tiled by start time, idle time skipped");
    {
        sc::image::video_tiler tiler{{.labels = false}};
        tiler.add(front1, "Front").add(rear, "Rear").add(front2, "Front");
        CHECK_EQ(tiler.cameras(), (std::vector<std::string>{"Front", "Rear"}));
        CHECK(tiler.start() == at(10, 30, 0));
        CHECK(tiler.end() == at(10, 30, 11));
        std::vector<long long> progress;
        const auto made = tiler.write(scratch / "tiled.mp4", [&](auto done, auto total) {
            CHECK_EQ(total.count(), 4000LL);
            progress.push_back(done.count());
        });
        CHECK_EQ(made.size, sc::size_i(128, 48));
        CHECK_EQ(made.frames, std::size_t{40}); // 3 s, then 1 s: 10:30:03 to 10:30:10 skipped
        CHECK_EQ(made.length.count(), 4000LL);
        CHECK(made.start == at(10, 30, 0));
        CHECK(made.end == at(10, 30, 11));
        CHECK(!progress.empty() && progress.back() == 4000);
        CHECK(bytes_of(scratch / "tiled.mp4").find("moov") < bytes_of(scratch / "tiled.mp4").find("mdat"));

        sc::image::video back{scratch / "tiled.mp4"};
        CHECK_EQ(back.size(), sc::size_i(128, 48));
        std::vector<sc::image::picture> frames;
        while (const auto frame = back.next()) frames.push_back(frame->picture);
        CHECK_EQ(frames.size(), std::size_t{40});
        if (frames.size() == 40) {
            // 10:30:00.5: front's frame 5, rear not yet.
            CHECK_NEAR(brightness(frames[5], 32, 24), 10 + 5 * 7, 8);
            CHECK_NEAR(brightness(frames[5], 96, 24), 0, 8);
            // 10:30:01.5: front's frame 15, rear's frame 5.
            CHECK_NEAR(brightness(frames[15], 32, 24), 10 + 15 * 7, 8);
            CHECK_NEAR(brightness(frames[15], 96, 24), 240 - 5 * 10, 8);
            // 10:30:10.5: the second front file's frame 5, rear done.
            CHECK_NEAR(brightness(frames[35], 32, 24), 100 + 5 * 10, 8);
            CHECK_NEAR(brightness(frames[35], 96, 24), 0, 8);
        }
    }

    SECTION("Idle time kept, labels, own grid");
    {
        sc::image::video_tiler tiler{{.fps = 5, .cell = {100, 75}, .columns = 1, .skip_idle = false}};
        tiler.add(front1, "Front").add(rear, "Rear").add(front2, "Front");
        const auto made = tiler.write(scratch / "labelled.mp4");
        CHECK_EQ(made.size, sc::size_i(100, 148)); // one column; 75 rounded down to 74
        CHECK_EQ(made.frames, std::size_t{55});    // 11 s at 5 a second
        sc::image::video back{scratch / "labelled.mp4"};
        const auto first = back.next();
        CHECK(first.has_value());
        if (first) {
            // White label text in the top left; the video below it.
            double brightest = 0;
            for (int x = 2; x < 60; ++x)
                for (int y = 2; y < 12; ++y) brightest = std::max(brightest, brightness(first->picture, x, y));
            CHECK(brightest > 200);
        }
    }

    SECTION("The tiler's mistakes");
    {
        sc::image::video_tiler tiler;
        CHECK_THROWS_AS(tiler.write(scratch / "none.mp4"), std::logic_error);
        CHECK_THROWS_AS(tiler.start(), std::logic_error);
        const auto nameless = scratch / "clip.mp4";
        std::filesystem::copy_file(front2, nameless);
        CHECK_THROWS_AS(tiler.add(nameless), std::runtime_error); // no start time
        CHECK_NOTHROW(tiler.add(nameless, "Given", at(9, 0, 0)));
        CHECK_THROWS_AS(tiler.add(scratch / "missing_20261209_103000.mp4"), std::runtime_error);
        CHECK_THROWS_AS(sc::image::video_tiler({.cell = {100, 0}}), std::invalid_argument);
        // Stopped part way (a time limit in the progress report): nothing left behind.
        sc::image::video_tiler stopped{{.fps = 10}};
        stopped.add(front1, "Front").add(rear, "Rear");
        CHECK_THROWS_AS(stopped.write(scratch / "stopped.mp4", [](auto, auto) { throw std::runtime_error("out of time"); }), std::runtime_error);
        CHECK(!std::filesystem::exists(scratch / "stopped.mp4"));
        CHECK(!std::filesystem::exists(scratch / "stopped.mp4.partial.mp4"));
    }

    std::filesystem::remove_all(scratch);
    TEST_SUMMARY();
}

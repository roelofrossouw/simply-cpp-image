// sc::image::raster: reading every format, the edits 1web's logos need, and writing without metadata.
#include <sc/image/raster.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

#include <sc_test.h>

using namespace std;
using sc::image::raster;
using sc::image::format;

namespace {
    // 0 to 255 per channel, as written.
    int red(const sc::color &c) { return int(std::lround(c.red() * 255)); }
    int green(const sc::color &c) { return int(std::lround(c.green() * 255)); }
    int blue(const sc::color &c) { return int(std::lround(c.blue() * 255)); }
    int alpha(const sc::color &c) { return int(std::lround(c.alpha() * 255)); }

    bool is(const sc::color &c, const int r, const int g, const int b, const int a = 255, const int slack = 0) {
        return std::abs(red(c) - r) <= slack && std::abs(green(c) - g) <= slack && std::abs(blue(c) - b) <= slack && std::abs(alpha(c) - a) <= slack;
    }

    std::string read_file(const std::filesystem::path &file) {
        std::ifstream in{file, std::ios::binary};
        return {std::istreambuf_iterator<char>{in}, {}};
    }

    // A JPEG with an EXIF orientation: 6, shown turned clockwise.
    std::string with_orientation(const std::string &jpeg, const int orientation) {
        std::string exif = "Exif"s + '\0' + '\0';
        exif += "II*"s + '\0' + "\x08\0\0\0"s.substr(0, 4);
        exif += std::string{"\x01\0", 2};                                   // one entry
        exif += std::string{"\x12\x01\x03\0\x01\0\0\0", 8};               // 0x0112, SHORT, 1
        exif += std::string(1, char(orientation)) + std::string{"\0\0\0", 3}; // its value
        exif += std::string{"\0\0\0\0", 4};                                 // no next IFD
        const auto length = exif.size() + 2;
        std::string segment = "\xFF\xE1"s + char(length >> 8) + char(length & 0xFF) + exif;
        return jpeg.substr(0, 2) + segment + jpeg.substr(2);
    }
}

int main() {
    const auto scratch = filesystem::temp_directory_path() / "sc-image-raster-test";
    filesystem::create_directories(scratch);

    SECTION("Colours as text");
    {
        CHECK(is(sc::image::color_of("white"), 255, 255, 255));
        CHECK(is(sc::image::color_of("green"), 0, 128, 0));
        CHECK(is(sc::image::color_of("Transparent"), 0, 0, 0, 0));
        CHECK(is(sc::image::color_of("#ff8000"), 255, 128, 0));
        CHECK(is(sc::image::color_of("#f80"), 255, 136, 0));
        CHECK(is(sc::image::color_of("#ff800080"), 255, 128, 0, 128));
        CHECK(is(sc::image::color_of("#f808"), 255, 136, 0, 136));
        CHECK(is(sc::image::color_of("rgb(10, 20, 30)"), 10, 20, 30));
        CHECK(is(sc::image::color_of("rgba(10,20,30,0.5)"), 10, 20, 30, 128));
        CHECK(is(sc::image::color_of(" black "), 0, 0, 0));
        CHECK_THROWS_AS(sc::image::color_of("whit"), std::invalid_argument);
        CHECK_THROWS_AS(sc::image::color_of("#12345"), std::invalid_argument);
        CHECK_THROWS_AS(sc::image::color_of("#ggg"), std::invalid_argument);
        CHECK_THROWS_AS(sc::image::color_of(""), std::invalid_argument);
    }

    SECTION("Formats");
    {
        CHECK_EQ(sc::image::name_of(format::jpeg), "JPEG");
        CHECK_EQ(sc::image::mime_type_of(format::webp), "image/webp");
        CHECK(sc::image::format_of("a/logo.JPEG") == format::jpeg);
        CHECK(sc::image::format_of("x.tif") == format::tiff);
        CHECK(!sc::image::format_of("x.pdf"));
    }

    SECTION("Blank images and pixels");
    {
        raster blank{{30, 20}, sc::color{1, 1, 1, 0}};
        CHECK_EQ(blank.size(), sc::size_i(30, 20));
        CHECK(blank.format() == format::png);
        CHECK(is(blank.pixel({3, 4}), 255, 255, 255, 0));
        blank.pixel({3, 4}, sc::image::color_of("rgb(1,2,3)"));
        CHECK(is(blank.pixel({3, 4}), 1, 2, 3));
        CHECK(is(blank.pixel({-1, 0}), 0, 0, 0, 0));
        blank.pixel({99, 99}, sc::color::Red); // outside: nothing
        CHECK_THROWS_AS((raster{{0, 5}, sc::color::White}), std::invalid_argument);
        const raster empty;
        CHECK(empty.empty());
        CHECK_THROWS_AS((void) empty.encoded(format::png), std::invalid_argument);
    }

    SECTION("Reading every format");
    {
        raster source{{40, 30}, sc::color::White};
        source.extent({40, 30}, {0, 0}, sc::color::White);
        raster red_box{{20, 10}, sc::color{1, 0, 0, 0.5}};
        source.composite(red_box, {5, 5});
        for (const auto type: {format::png, format::jpeg, format::webp, format::bmp, format::tiff}) {
            const auto bytes = source.encoded(type, 100);
            const auto back = raster::decode(bytes);
            CHECK_EQ(back.size(), sc::size_i(40, 30));
            CHECK(back.format() == type);
            CHECK_MSG(is(back.pixel({10, 10}), 255, 128, 128, 255, 6), std::string{sc::image::name_of(type)} + " keeps its pixels");
        }
        const auto gif = raster::open("resource/tiny.gif");
        CHECK_EQ(gif.size(), sc::size_i(4, 2));
        CHECK(gif.format() == format::png); // GIF isn't written
        CHECK(is(gif.pixel({0, 0}), 255, 0, 0));
        CHECK(is(gif.pixel({1, 0}), 0, 255, 0));
        CHECK(is(gif.pixel({2, 1}), 0, 255, 0));
        CHECK_EQ(alpha(gif.pixel({3, 0})), 0);
        CHECK_EQ(alpha(gif.pixel({0, 1})), 0);
        const auto photo = raster::open("resource/test.jpg");
        CHECK_EQ(photo.size(), sc::size_i(640, 427));
        CHECK(photo.format() == format::jpeg);
        CHECK_THROWS_AS((void) raster::decode("not an image"), std::runtime_error);
        CHECK_THROWS_AS((void) raster::decode("\x89PNG\r\n\x1a\n broken"), std::runtime_error);
        CHECK_THROWS_AS((void) raster::open("resource/no-such.png"), std::runtime_error);
    }

    SECTION("PNG alpha kept; JPEG laid on white");
    {
        raster half{{8, 8}, sc::color{0, 0, 1, 0.5}};
        const auto png = raster::decode(half.encoded(format::png));
        CHECK(is(png.pixel({1, 1}), 0, 0, 255, 128, 1));
        const auto jpeg = raster::decode(half.encoded(format::jpeg, 100));
        CHECK(is(jpeg.pixel({1, 1}), 127, 127, 255, 255, 4));
        const auto webp = raster::decode(half.encoded(format::webp, 100));
        CHECK(is(webp.pixel({1, 1}), 0, 0, 255, 128, 1));
        CHECK_THROWS_AS((void) half.encoded(format::gif), std::invalid_argument);
        CHECK_THROWS_AS((void) half.encoded(format::jpeg, 0), std::invalid_argument);
    }

    SECTION("EXIF orientation applied, metadata not written");
    {
        raster tall{{20, 10}, sc::color::White};
        tall.composite(raster{{5, 10}, sc::color::Black}, {0, 0}); // black on the left
        const auto turned = with_orientation(tall.encoded(format::jpeg, 95), 6);
        CHECK(turned.find("Exif") != std::string::npos);
        const auto read = raster::decode(turned);
        CHECK_EQ(read.size(), sc::size_i(10, 20)); // upright: turned clockwise
        CHECK(is(read.pixel({5, 1}), 0, 0, 0, 255, 30)); // the left edge is now the top
        CHECK(is(read.pixel({5, 18}), 255, 255, 255, 255, 30));
        CHECK(read.encoded(format::jpeg).find("Exif") == std::string::npos);
    }

    SECTION("Trim with fuzz");
    {
        raster logo{{50, 40}, sc::color::White};
        logo.composite(raster{{10, 6}, sc::color::Black}, {20, 15});
        logo.pixel({2, 2}, sc::image::color_of("rgb(252,252,252)")); // near white: fuzz takes it
        raster exact{logo};
        exact.trim();
        CHECK_EQ(exact.size(), sc::size_i(28, 19)); // from the near-white pixel at (2, 2) to the box
        logo.trim(1000.0 / 65535);
        CHECK_EQ(logo.size(), sc::size_i(10, 6));
        CHECK(is(logo.pixel({0, 0}), 0, 0, 0));
        raster plain{{9, 9}, sc::color::White};
        plain.trim(0.1);
        CHECK_EQ(plain.size(), sc::size_i(9, 9)); // all one colour: as it was
        CHECK_THROWS_AS(plain.trim(2), std::invalid_argument);
        raster clear{{20, 20}, sc::color::Transparent};
        clear.composite(raster{{4, 4}, sc::color::Blue}, {8, 2});
        clear.trim();
        CHECK_EQ(clear.size(), sc::size_i(4, 4));
    }

    SECTION("Border, crop, extent");
    {
        raster box{{10, 4}, sc::color::Black};
        box.border(sc::color::White, {23, 6});
        CHECK_EQ(box.size(), sc::size_i(56, 16));
        CHECK(is(box.pixel({22, 6}), 255, 255, 255));
        CHECK(is(box.pixel({23, 6}), 0, 0, 0));
        box.crop({20, 5, 100, 100});
        CHECK_EQ(box.size(), sc::size_i(36, 11));
        CHECK_THROWS_AS(box.crop({200, 0, 5, 5}), std::invalid_argument);

        raster logo{{20, 60}, sc::color::Black};
        logo.extent({20, 110}, {0, 95 - 60}, sc::color::White); // its bottom on row 95
        CHECK_EQ(logo.size(), sc::size_i(20, 110));
        CHECK(is(logo.pixel({0, 34}), 255, 255, 255));
        CHECK(is(logo.pixel({0, 35}), 0, 0, 0));
        CHECK(is(logo.pixel({0, 94}), 0, 0, 0));
        CHECK(is(logo.pixel({0, 95}), 255, 255, 255));
        logo.extent({20, 110}, {-2, 0}, sc::color::White); // two to the left
        CHECK(is(logo.pixel({17, 50}), 0, 0, 0));
        CHECK(is(logo.pixel({18, 50}), 255, 255, 255));
        raster see_through{{4, 4}, sc::color::Transparent};
        see_through.extent({6, 6}, {1, 1}, sc::image::color_of("green"));
        CHECK(is(see_through.pixel({2, 2}), 0, 128, 0)); // laid over the background
    }

    SECTION("Resize keeps the aspect ratio");
    {
        raster wide{{400, 100}, sc::color::Red};
        wide.resize({200, 0});
        CHECK_EQ(wide.size(), sc::size_i(200, 50));
        wide.resize({0, 100});
        CHECK_EQ(wide.size(), sc::size_i(400, 100));
        CHECK(is(wide.pixel({200, 50}), 255, 0, 0, 255, 1));
        wide.resize({33, 77});
        CHECK_EQ(wide.size(), sc::size_i(33, 77));
        CHECK_THROWS_AS(wide.resize({0, 0}), std::invalid_argument);

        // Transparent pixels' colour doesn't bleed into the edge.
        raster edge{{20, 20}, sc::color{0, 0, 0, 0}};
        edge.composite(raster{{10, 20}, sc::color::White}, {10, 0});
        edge.resize({7, 7});
        for (int x = 0; x < 7; ++x) {
            const auto c = edge.pixel({x, 3});
            if (alpha(c) > 0) CHECK_MSG(red(c) > 245, "no dark fringe at x " + std::to_string(x));
        }
    }

    SECTION("Composite, transparent, opacity, gradient, flip and flop");
    {
        raster canvas{{10, 10}, sc::color::White};
        canvas.composite(raster{{4, 4}, sc::color{1, 0, 0, 0.5}}, {-2, -2});
        CHECK(is(canvas.pixel({1, 1}), 255, 127, 127, 255, 1));
        CHECK(is(canvas.pixel({2, 2}), 255, 255, 255));

        raster logo{{10, 10}, sc::image::color_of("rgb(250,250,250)")};
        logo.pixel({5, 5}, sc::color::Black);
        logo.transparent(sc::color::White, 6500.0 / 65535);
        CHECK_EQ(alpha(logo.pixel({0, 0})), 0);
        CHECK_EQ(alpha(logo.pixel({5, 5})), 255);
        raster strict{{3, 3}, sc::image::color_of("rgb(250,250,250)")};
        strict.transparent(sc::color::White);
        CHECK_EQ(alpha(strict.pixel({0, 0})), 255);

        logo.opacity(0.3);
        CHECK_EQ(alpha(logo.pixel({5, 5})), 76);
        CHECK_THROWS_AS(logo.opacity(1.5), std::invalid_argument);

        const auto fade = raster::gradient({5, 11}, sc::color::Transparent, sc::color::White);
        CHECK_EQ(alpha(fade.pixel({0, 0})), 0);
        CHECK(is(fade.pixel({0, 5}), 255, 255, 255, 128, 1)); // white, half seen: not grey
        CHECK(is(fade.pixel({0, 10}), 255, 255, 255));

        raster marks{{3, 2}, sc::color::White};
        marks.pixel({0, 0}, sc::color::Black);
        marks.flip();
        CHECK(is(marks.pixel({0, 1}), 0, 0, 0));
        marks.flop();
        CHECK(is(marks.pixel({2, 1}), 0, 0, 0));
    }

    SECTION("Rotate");
    {
        raster bar{{20, 10}, sc::color::Black};
        bar.pixel({0, 0}, sc::color::Red);
        bar.rotate(90, sc::color::White);
        CHECK_EQ(bar.size(), sc::size_i(10, 20));
        CHECK(is(bar.pixel({9, 0}), 255, 0, 0)); // the top left went to the top right
        bar.rotate(-90, sc::color::White);
        CHECK(is(bar.pixel({0, 0}), 255, 0, 0));
        bar.rotate(360 + 180, sc::color::White);
        CHECK(is(bar.pixel({19, 9}), 255, 0, 0));
        raster square{{10, 10}, sc::color::Black};
        square.rotate(45, sc::color::White);
        CHECK_EQ(square.size(), sc::size_i(15, 15));
        CHECK(is(square.pixel({0, 0}), 255, 255, 255)); // a corner: background
        CHECK(is(square.pixel({7, 7}), 0, 0, 0));
    }

    SECTION("Lines");
    {
        raster logo{{300, 110}, sc::color::White};
        logo.draw(sc::line{{2, 95}, {2000, 95}}, sc::graphics::stroke{sc::image::color_of("green")});
        CHECK(is(logo.pixel({100, 95}), 0, 128, 0, 255, 2));
        CHECK(is(logo.pixel({1, 95}), 255, 255, 255, 255, 60)); // before its start (antialiased edge)
        CHECK(is(logo.pixel({100, 94}), 255, 255, 255)); // one row only
        CHECK(is(logo.pixel({100, 96}), 255, 255, 255));
        CHECK(is(logo.pixel({2, 95}), 128, 192, 128, 255, 2)); // half of the first pixel
        raster thick{{20, 20}, sc::color::White};
        thick.draw(sc::line{{0, 10}, {20, 10}}, sc::graphics::stroke{sc::color::Black, 3});
        CHECK(is(thick.pixel({5, 9}), 0, 0, 0) && is(thick.pixel({5, 11}), 0, 0, 0) && is(thick.pixel({5, 12}), 255, 255, 255));
        raster slant{{20, 20}, sc::color::White};
        slant.draw(sc::line{{0, 0}, {19, 19}}, sc::graphics::stroke{sc::color{0, 0, 0, 0.5}});
        CHECK(is(slant.pixel({10, 10}), 128, 128, 128, 255, 40)); // half-seen black, mostly covered
        CHECK(is(slant.pixel({10, 0}), 255, 255, 255));
    }

    SECTION("Saving by extension");
    {
        raster logo{{12, 8}, sc::color::Blue};
        const auto file = scratch / "logo.png";
        logo.save(file);
        CHECK(read_file(file).starts_with("\x89PNG"));
        logo.save(scratch / "logo.JPG", 80);
        CHECK(read_file(scratch / "logo.JPG").starts_with("\xFF\xD8\xFF"));
        CHECK_EQ(raster::open(scratch / "logo.JPG").size(), sc::size_i(12, 8));
        CHECK_THROWS_AS(logo.save(scratch / "logo.pdf"), std::invalid_argument);
        CHECK_THROWS_AS(logo.save(scratch / "logo.gif"), std::invalid_argument);
        CHECK_THROWS_AS(logo.save(scratch / "no-such-folder" / "logo.png"), std::runtime_error);
        logo.format(format::webp);
        CHECK(logo.encoded().starts_with("RIFF"));
        CHECK_THROWS_AS(logo.format(format::gif), std::invalid_argument);
        const raster copy{logo};
        logo.pixel({0, 0}, sc::color::Red);
        CHECK(is(copy.pixel({0, 0}), 0, 0, 255)); // copies are independent
    }

    filesystem::remove_all(scratch);
    TEST_SUMMARY();
}

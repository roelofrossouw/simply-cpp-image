# simply-cpp-image

C++20 wrapper around OpenCV for loading, saving, displaying, drawing on and pre-processing images,
plus SVG rendering (`sc::image::svg2png`: SVG read by sc-graphics' `sc::graphics::drawing`, drawn with OpenCV),
`svg2img`, a tool that turns SVG files into PNG, JPEG, WebP, BMP or TIFF images, and
`sc::image::quality` with its tool `image-quality`: is a camera's picture fit to look at, or is the
camera covered, blacked out, out of focus or sending broken files, and `sc::image::raster`: images
with alpha for editing (logos trimmed, framed, scaled and laid on a canvas), in place of ImageMagick.

**Documentation:** the [simply-cpp wiki](https://github.com/roelofrossouw/simply-cpp/wiki) has an [images guide](https://github.com/roelofrossouw/simply-cpp/wiki/Images) and the [sc-image reference](https://github.com/roelofrossouw/simply-cpp/wiki/Reference-sc-image), plus [getting started](https://github.com/roelofrossouw/simply-cpp/wiki/Getting-Started) for the whole suite.

The public API uses the `sc` namespace and the supporting value types from `simply-cpp` (sc-core).

## Install

### Homebrew (macOS)

```bash
curl -fsSL https://apt.roelof.co.za/setup.sh | bash # taps roelofrossouw/sc - same command as the apt one below
brew install simply-cpp simply-cpp-image
```

### apt (Ubuntu)

```bash
curl -fsSL https://apt.roelof.co.za/setup.sh | bash # registers the apt repo - same command as the brew one above
sudo apt -y install simply-cpp-dev simply-cpp-image-dev
```

## Dependencies

- **simply-cpp (sc-core) and simply-cpp-geometry (sc-geometry)** - sc-image's CMake package finds them itself, and `simply-cpp-image-dev` (apt) and the `simply-cpp-image` formula pull them in.
- **OpenCV** (core, imgproc, imgcodecs, dnn, ml and videoio) - `libopencv-dev` on apt, `opencv` on brew; installed automatically if missing when building from source. It's dynamically linked, so it must also be present on whichever machine runs a binary linked against sc-image - the build does not bundle it.
- **simply-cpp-graphics (sc-graphics)** - the canvas sc::image::picture implements, and the SVG reader
  `sc::image::svg2png` uses.
- **giflib** - `sc::image::raster` reads GIF with it (OpenCV reads GIF only from 4.11): `libgif-dev`
  on apt, `giflib` on brew; installed automatically if missing when building from source.

## Usage

```cmake
find_package(sc-image CONFIG REQUIRED)

add_executable(myapp main.cpp)
target_link_libraries(myapp PRIVATE sc::sc-image)
```

### Loading and editing images

```cpp
#include <sc/image/image.h>

sc::image::picture image{"input.jpg"}; // throws std::runtime_error if it can't be read

const auto cropped = image.cropped({0, 0, 320, 240});
auto resized = cropped.resized({160, 120}); // not const: drawing changes it
resized.draw(sc::graphics::text{"preview", {10, 24}, {"sans-serif", 16}}, sc::color::White);
resized.save("output.jpg");
```

`resized()`, `cropped()`, and `side_by_side()` return new images. The two images passed to `side_by_side()` must have the same height. `resize_to()`, `crop()`, the drawing methods, and `snap_to_size()` modify the current image.

An `sc::image::picture` is an `sc::graphics::canvas` (sc-graphics), so shapes and text are drawn on it with the same
calls as on an `sc::pdflite::writer`: `draw(shape, appearance)`, in pixels. An `sc::graphics::appearance` is a stroke (a
colour and a width; black, 1 pixel by default) and a fill (a colour; none by default): a colour
converts to an outline, `{stroke, fill}` gives both, `sc::graphics::appearance::filled(fill)` only the inside.
Points are rounded to whole pixels, edges antialiased, and clip paths honoured. Colours are blended by their alpha
(stroke and fill opacity), and a fully transparent one isn't drawn at all:

```cpp
sc::image::picture canvas{"input.jpg"};
canvas.draw(sc::rect{10, 10, 80, 40});                                       // black outline, 1 pixel
canvas.draw(sc::rounded_rect{sc::rect{10, 10, 80, 40}, 6}, sc::graphics::stroke{sc::color::Red, 2}); // rounded corners
canvas.draw(sc::rotated_rect{{50, 50}, {80, 40}, 15}, sc::color::Blue);       // a colour: a stroke 1 wide
canvas.draw(sc::polygon{{10, 10}, {90, 10}, {50, 50}}, {sc::color::Black, sc::color{"gold"}});
canvas.draw(sc::circle{{50, 50}, 20}, sc::graphics::appearance::filled(sc::color::White)); // filled only
canvas.draw(sc::graphics::text{"label", {10, 24}, {"sans-serif", 16}}, sc::color::White); // baseline at y = 24
canvas.draw(sc::line{{0, 0}, {100, 100}}, sc::graphics::stroke{sc::color::Red, 2});
for (const auto &contour: canvas.find_contours()) canvas.draw(contour, sc::graphics::stroke{sc::color::Blue, 2});
```

Text is drawn in the installed face `font.face()` finds (fontconfig's substitute when the family
isn't installed), from its glyph outlines, with `font.size` as the em in pixels, and measured in
the same face, so anchored and laid-out text lines up. Colours are blended by their alpha. Only
without any outline font do OpenCV's Hershey fonts stand in.

`find_contours()` gives the outline of each white (non-zero) area as an `sc::polygon_i`, drawn like
any other polygon.

To display two equal-height images together:

```cpp
sc::image::picture left_face{"left.jpg"};
sc::image::picture right_face{"right.jpg"};
const auto comparison = sc::image::picture::side_by_side(left_face, right_face);
comparison.save("comparison.jpg");
```

### Editing images with alpha (`sc::image::raster`)

`sc::image::raster` holds eight-bit RGBA pixels. It reads PNG, JPEG (turned upright by its EXIF
orientation), GIF, WebP, BMP and TIFF (their first frame or page), and writes PNG, JPEG, WebP, BMP
and TIFF without the source's metadata. JPEG and BMP have no alpha, so it lays the image on white
for them. The edits work in place:

```cpp
#include <sc/image/raster.h>

auto logo = sc::image::raster::open("upload.png");
logo.border(sc::color::White, {10, 10});
logo.trim(5000.0 / 65535);                        // fuzz from 0 to 1, as ImageMagick measures it
logo.resize({0, 300});                             // 0: kept in proportion
sc::image::raster canvas{{776, 300}, sc::color::White};
canvas.composite(logo, {776 - logo.size().width(), 0});
canvas.draw(sc::line{{2, 95}, {2000, 95}}, sc::graphics::stroke{sc::image::color_of("green")});
canvas.save("logo.jpg", 90);                       // the format from the extension
```

There is also `crop()`, `extent()` (a new canvas, the image placed at an offset that may be
negative), `transparent()` (colours within a fuzz made transparent), `opacity()`,
`raster::gradient()` (vertical, alpha premultiplied, so transparent to white fades in white), `flip()`,
`flop()`, `rotate()` (any angle; the canvas grows) and `pixel()` to read or set one pixel.
`sc::image::color_of()` reads CSS colours plus `#rrggbbaa`, and throws for text that isn't one.
Resizing averages areas to shrink and uses Lanczos to grow, with alpha premultiplied so transparent
pixels don't darken the edges.

### Warnings about damaged files

libjpeg warns on stderr about a damaged JPEG ("Corrupt JPEG data: premature end of data
segment") while reading it as far as it goes. On Linux these follow `sc::image::picture`'s log level:
written at `sc::log_level::warning` (the default) and above, so
`sc::image::log_level(sc::log_level::error)` keeps them quiet. (OpenCV, which reads the files,
has no setting for this, so sc-image takes the place of libjpeg's `jpeg_std_error()`; on macOS
the warnings are always written.)

### DNN preprocessing

Call `generate_blob()` before accessing `blob()`, `blob_size()`, or the blob shape methods. The returned pointers refer to storage owned by the `image` object and can be invalidated by subsequent image processing.

```cpp
image.generate_blob(1.0 / 255.0, 0.0, true);
const float* data = image.blob();
const size_t count = image.blob_size();
```

To create an image from a float blob, provide contiguous RGB planes in `[1, 3, height, width]` order. For a `[0, 1]` blob:

```cpp
sc::image::picture image = sc::image::picture::from_blob(data, width, height);
```

To reverse `generate_blob()` normalization (including centered ranges such as `[-0.5, 0.5]`), pass the same scale, mean, and channel-swap arguments used to generate it:

```cpp
sc::image::picture image = sc::image::picture::from_blob(data, width, height, 1.0 / 255.0, 127.5, true);
```

### SVG to images

```cpp
const std::string png = sc::image::svg2png::from_file("logo.svg");                        // its own size
const std::string big = sc::image::svg2png::from_string(svg, 800, 0, sc::color::White);  // 800 wide, on white
const sc::size own = sc::image::svg2png::size(svg);                                     // its width and height
sc::image::picture{big}.save("logo.jpg", 90);                                             // JPEG at quality 90
```

A width or height of 0 keeps the aspect ratio; both 0 is the SVG's own size. It draws what
sc-graphics reads and OpenCV draws: paths, the basic shapes, groups, transforms, flat colours and
strokes, opacity (fill-opacity, stroke-opacity, opacity, inherited from groups), and text in its
font's own glyphs, measured in the same font, so `text-anchor` lines up.

Clip paths are drawn, smooth-edged, and so is a white mask (read as a clip); paths fill by their
fill rule (nonzero or even-odd), open outlines as if closed.

Images (PNG or JPEG, an `sc::graphics::bitmap`, an SVG `<image>`'s data: URI) are decoded and resampled into
place, their alpha honoured. Linear gradients are drawn too. TODO: radial gradients (drawn in their middle colour), masks by
their luminance, and a gradient's stop opacity; a transparent background comes out white.

### Video files

`sc::image::video` (`video.h`) reads a video a frame at a time through OpenCV's videoio (FFmpeg on Ubuntu
and Homebrew, so MP4, MOV, MKV, AVI and the rest). Each frame is an `sc::image::picture`, three-channel BGR
like a loaded photo, with its number and its time in the video:

```cpp
sc::image::video clip{"dashcam.mp4"};                      // throws std::runtime_error if it isn't a video
clip.size();                                        // [704,576]: pixels
clip.fps();                                         // 15: frames a second, as the file declares
clip.duration();                                    // 15000ms
while (const auto frame = clip.next(std::chrono::seconds(1))) // a frame a second; next() gives every one
    frame->picture.save("at-" + std::to_string(frame->time.count()) + "ms.jpg");
```

`next(every)` takes the frame nearest each time `every` apart (the first frame's, then every after
it, within half a frame), so a frame rate that doesn't divide `every` doesn't make them drift; the
frames between are skipped without being decoded. sc-ai's `sc-ai-demo --video` runs YOLO this way.

### Writing video, and dashcams tiled into one

`sc::image::video_writer` (`video_writer.h`) writes frames to an H.264 MP4 (High profile, 4:2:0, no
sound) with its index in front, so a browser's `<video>` plays it while it downloads. It writes to
`<file>.partial.mp4` and renames on `close()`, so a half-written video never sits under the real name.

`sc::image::video_tiler` (`video_tiler.h`) puts several cameras' videos side by side in one, lined up by
when each was recorded: a vehicle's front, rear and cabin dashcams playing together. Files with the
same camera name share a cell, one after the other (dashcams write a file every minute or three). Each
cell is labelled with the camera and the time it shows; a camera without video at a moment is black
("no video"), and stretches with no video at all (a parked vehicle) are skipped unless `skip_idle` is off.

```cpp
sc::image::video_tiler tiler;                       // or {{.fps = 15, .cell = {640, 360}, .columns = 2}}
tiler.add("20261209_103000_F.mp4", "Front")         // start time from the file name
     .add("20261209_103002_F.mp4", "Front")         // the next file: same cell
     .add("20261209_103000_R.mp4", "Rear")
     .add("cabin.mp4", "Cabin", start);             // or given
const auto made = tiler.write("tiled.mp4");         // made.size, .frames, .length, .start, .end
```

A start time comes from the file name (`20261209_103015`, `2026_1209_103015`, `2026-12-09 10.30.15`,
`261209-103015`, ...), else from the MP4's own creation time, else `add()` throws: give it. Times are
taken as written, without a time zone. The fps defaults to the fastest input's (at most 30), the cell to
the largest input's shape with the grid at most 1920 wide. Three 1080p/720p cameras at 30 fps tile at
about 4x real time on an M1 Max.

### Camera pictures' quality

`sc::image::quality` (`image_quality.h`) tells whether a camera's picture is fit to look at, from
plain measurements (no model; a few milliseconds a picture after decoding). The picture is greyed
and scaled to 640 wide first, so the numbers don't depend on its size, and cut into a 4 x 4 grid of
cells measured each on its own:

```cpp
const auto quality = sc::image::quality::of(std::filesystem::path{"snapshot.jpg"}); // or of(image), of_bytes(bytes)
to_string(quality.outcome);   // "ok", "corrupt", "uniform", "covered", "dark", "bright" or "blurred"
quality.reason;               // why it's corrupt: "JPEG cut short (no end marker)", ...
quality.sharpness;            // the cells' median variance of the Laplacian: under 35 is blurred
quality.brightness;           // average grey, 0 to 255: under 30 dark, over 230 bright
quality.contrast;             // the greys' standard deviation: under 4 is one colour (uniform)
quality.empty_share;          // the share of lit cells with nothing in them: half or more is covered
quality.colourfulness;        // Hasler and Süsstrunk's: under about 5 is grey (infrared at night)
quality.fingerprint;          // 64 bits, for a camera sending the same picture again
```

The verdict is the first that holds, in that order: corrupt (not an image, or a JPEG without its end
marker), uniform, dark, bright, covered, blurred, else ok. The limits are an
`sc::image::quality::limits` (`of(picture, limits)`). The sharpness is the cells' median so that a
camera's own date and time, sharp text on a blurred picture, doesn't make it look sharp.

A frozen camera sends the same picture again: `sc::image::quality::differs(last, quality.fingerprint)`
counts the bits that differ, under about 5 being the same picture. Keeping each camera's last
fingerprint is the caller's part, and a parked vehicle's camera sees the same scene too.

## image-quality

`image-quality`, installed with the runtime package, measures pictures from the command line, to
look through a camera's pictures or to try other limits:

```bash
image-quality snapshots/                      # a line per picture, the folder read through by name
image-quality snapshots/ --html sheet.html    # and a contact sheet, worst first, filtered by verdict
image-quality a.jpg b.jpg --blurred 40 --dark 20
```

Each line is tab separated: verdict, sharpness, brightness, contrast, colourfulness, empty cells %,
fingerprint, the bits it differs by from the picture before it in its folder, size, file (and why
it's corrupt). `--help` lists the options.

## svg2img

`svg2img`, installed with the runtime package, renders SVG files from the command line:

```bash
svg2img logo.svg                         # logo.png next to it, at the SVG's own size
svg2img logo.svg -t jpg -s 2             # logo.jpg, twice the size, on white
svg2img logo.svg thumb.webp -W 120       # 120 wide, the height in proportion
svg2img logo.svg -H 300 -b "#ffeedd"     # 300 high, on a cream background
```

The type comes from `--type` (png, jpg, webp, bmp, tiff), else the output's extension, else PNG;
without an output the input's name gets the type's extension. `--quality` (1 to 100, 95 by
default) sets JPEG and WebP quality. Images go on white unless `--background` gives another colour.
It draws what `sc::image::svg2png` does (see the TODO above). `--help` lists the options.

## Demo

`sc-image-demo` renders a built-in SVG to PNG, then loads, resizes, draws on and
saves it, showing each call with what it returned and writing only to the
temporary directory. Pass an image file to start from that instead; `--help` lists the options. It is
installed with the runtime package (`simply-cpp-image`), so it also shows an
installation works without the `-dev` package. It is a demonstration, not a
test, so CTest doesn't run it:

```bash
sc-image-demo
sc-image-demo photo.jpg
```

Its source is `examples/sc-image-demo.cpp`; the code below is copied from it at
configure time, so it always matches code that compiles:

<!-- sc-example: examples/sc-image-demo.cpp -->
```cpp
if (source.empty()) {
    sc::console::heading("Rendering an SVG to PNG (sc::image::svg2png)");
    const std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200">)"
                            R"(<rect width="320" height="200" fill="#2a6f97"/>)"
                            R"(<circle cx="160" cy="100" r="70" fill="#f4d35e"/></svg>)";
    const auto png = sc::image::svg2png::from_string(svg);
    sc::console::show_text("sc::image::svg2png::from_string(svg)", std::to_string(png.size()) + " bytes of PNG");
    source = (folder / "sc-image-demo.png").string();
    std::ofstream{source, std::ios::binary} << png;
}

sc::console::heading("Loading and editing (OpenCV)");
const sc::image::picture image{source};
sc::console::step("const sc::image::picture image{source};   // " + source);
SC_SHOW(image.size());
auto preview = image.resized({160, 100});
sc::console::step("auto preview = image.resized({160, 100});");
SC_SHOW(preview.size());
SC_STEP(preview.draw(sc::rect{10, 10, 140, 80}, sc::graphics::stroke{sc::color::White, 2}));
SC_STEP(preview.draw(sc::graphics::text{"simply-cpp", {20, 56}, sc::graphics::font::bold("sans-serif", 18)}, sc::color::White));

sc::console::heading("Saving");
SC_SHOW(preview.save(output));
```
<!-- /sc-example -->

More demos, installed alongside it, each runnable without arguments (`sc-image-transform` also takes `--help`):

| Demo | Shows |
|---|---|
| `sc-image-shapes` | finding outlines (`find_contours`) and fitted rotated rectangles (`find_min_area_rects`) in rendered shapes, and drawing sc-core geometry back on |
| `sc-image-transform [image]` | resizing, cropping, rotating, straightening a tilted area (`deskewed`), grayscale, `side_by_side`, and preparing a network's input (`snap_to_size`, `generate_blob`, `from_blob`) |

## Requirements

- CMake 3.22 or newer
- A C++20 compiler
- OpenCV with the `core`, `ml`, `imgproc`, `imgcodecs`, `dnn`, and (on non-Apple platforms) `calib3d` components - install it yourself before configuring if you're not using the Homebrew/apt package (see Dependencies above)

## Building and testing

```bash
cmake -B build -S .
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Other ways to use it

The packages above are the simplest route. sc-image can also be built from source, with
CMake's `FetchContent` or as a git submodule (`add_subdirectory`), from
https://github.com/roelofrossouw/simply-cpp-image. It builds sc-core too when it isn't installed (`-DFETCH_SC=ON` always does).

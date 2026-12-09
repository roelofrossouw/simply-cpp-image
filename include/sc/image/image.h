// sc-image: sc::image (OpenCV, an sc-graphics canvas), sc::image::video (video files, frame by frame),
// sc::image::video_writer (H.264 MP4 for browsers), sc::image::video_tiler (cameras' videos tiled by time),
// sc::image::quality (is a camera's picture fit to look at), sc::image::svg2png (SVG through sc-graphics' drawing)
// and sc::image::raster (images with alpha for editing: trim, border, resize, extent, composite).
#include <sc/image/image_quality.h>
#include <sc/image/opencv.h>
#include <sc/image/raster.h>
#include <sc/image/svg2png.h>
#include <sc/image/video.h>
#include <sc/image/video_tiler.h>
#include <sc/image/video_writer.h>
// One black 64x64 VP9 key frame (31 bytes), the whole of the video PS5 plays in place of the game's movies: the console's
// FFmpeg has no libavformat (no WebM / MP4 demuxer), so movie.c's PS5 extractor hands the game's decoder this one packet
// K_BLANK_FRAMES times (30 fps, a second), then the end of the stream - a movie that plays black and finishes, never one
// that hangs or can't be opened. The console's libavcodec has the VP9 decoder (and VP8, AV1 through dav1d), not H.264.
// Made with:
//   ffmpeg -f lavfi -i color=black:s=64x64:r=30 -frames:v 1 -c:v libvpx-vp9 -g 1 -pix_fmt yuv420p -f ivf black.ivf
// (the IVF's one frame, without its 12-byte frame header)
#pragma once
#define K_BLANK_W 64
#define K_BLANK_H 64
#define K_BLANK_FPS 30
#define K_BLANK_FRAMES 30
static const unsigned char k_blank_vp9[] = {
   0x82,0x49,0x83,0x42,0x00,0x03,0xf0,0x03,0xf6,0x00,0x38,0x24,0x1c,0x18,0x4a,0x00,
   0x00,0x30,0x60,0x00,0x00,0x67,0x3f,0xff,0xff,0x56,0x45,0x64,0xee,0xcc,0x00
};

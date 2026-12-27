// Makes the example pictures of the README: the test picture as the radio decodes
// it, while it moves and after it stopped. Uses the encoder of the Mac app.
//
// Build: clang++ -std=c++17 -O2 -Ifirmware/tx16smk3 -Iapp -I"$(brew --prefix jpeg-turbo)/include"
//   docs/pictures.cpp "$(brew --prefix jpeg-turbo)/lib/libturbojpeg.a" -lz -o /tmp/pictures
// Run: /tmp/pictures docs/images
#include <zlib.h>

#include <cstdio>
#include <functional>
#include <string>

#include "encoder.h"

using namespace pcscreen;
using Pixels = std::vector<uint32_t>;

static void draw(Pixels& px, int f)  // like testPattern() in app/main.mm
{
  const int bx = 400 + (int)(300 * sin(f * .05)), by = 240 + (int)(150 * cos(f * .037));
  for (int y = 0; y < (int)SCREEN_H; y++)
    for (int x = 0; x < (int)SCREEN_W; x++) {
      uint32_t r = (x + f * 2) * 255 / 1100 & 255, g = y * 255 / 480, b = (x / 4 + y / 4 + f) & 255;
      if (y > 380 && x < 500 && ((x * 7 + f * 14) / 23 + y / 3) % 3 == 0) r = g = b = 235;
      const int d = (x - bx) * (x - bx) + (y - by) * (y - by);
      if (d < 3600) r = 255, g = 80 + d / 30, b = 40;
      px[y * SCREEN_W + x] = r << 16 | g << 8 | b;
    }
}

static void show(tjhandle tj, const app::EncodedFrame& frame, Pixels& lcd)
{
  Header h;
  memcpy(&h, frame.bytes.data(), sizeof(h));
  pcscreen::Rect r;
  const uint8_t* data;
  for (unsigned i = 0; i < h.rects && frameRect(h, frame.bytes.data(), i, r, data); i++)
    if (!tj3DecompressHeader(tj, data, r.len))
      tj3Decompress8(tj, data, r.len, (uint8_t*)&lcd[r.y * SCREEN_W + r.x], SCREEN_W * 4, TJPF_BGRX);
}

static void savePng(const std::string& path, uint32_t w, uint32_t h, std::function<uint32_t(int, int)> at)
{
  std::vector<uint8_t> raw;
  for (uint32_t y = 0; y < h; y++) {
    raw.push_back(0);
    for (uint32_t x = 0; x < w; x++)
      for (int shift : {16, 8, 0}) raw.push_back(at(x, y) >> shift);
  }
  uLongf size = compressBound(raw.size());
  std::vector<uint8_t> packed(size);
  compress2(packed.data(), &size, raw.data(), raw.size(), 9);
  FILE* f = fopen(path.c_str(), "wb");
  auto big = [](uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (24 - 8 * i); };
  auto chunk = [&](const char* type, const uint8_t* data, uint32_t n) {
    uint8_t b[4];
    big(b, n), fwrite(b, 1, 4, f), fwrite(type, 1, 4, f), fwrite(data, 1, n, f);
    uint32_t crc = crc32(0, (const uint8_t*)type, 4);
    if (n) crc = crc32(crc, data, n);
    big(b, crc), fwrite(b, 1, 4, f);
  };
  uint8_t head[13] = {0, 0, 0, 0, 0, 0, 0, 0, 8, 2, 0, 0, 0};
  big(head, w), big(head + 4, h);
  fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
  chunk("IHDR", head, 13), chunk("IDAT", packed.data(), size), chunk("IEND", nullptr, 0);
  fclose(f);
}

int main(int argc, char** argv)
{
  if (argc < 2) return 2;
  const std::string out = argv[1];
  tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
  tj3Set(tj, TJPARAM_FASTUPSAMPLE, 1);  // like the radio
  Pixels px(SCREEN_W * SCREEN_H), lcd(SCREEN_W * SCREEN_H);
  app::Encoder encoder;
  encoder.inPlace = true;
  app::EncodedFrame frame;
  uint16_t seq = 0;
  constexpr int LAST = 316;
  for (int f = LAST - 120; f <= LAST; f++) {
    draw(px, f);
    encoder.encode((const uint8_t*)px.data(), ++seq, frame);
    show(tj, frame, lcd);
  }
  const Pixels moving = lcd;
  printf("moving: %zu bytes, quality %d\n", frame.bytes.size(), frame.quality);
  int more = 0;
  while (encoder.encode((const uint8_t*)px.data(), ++seq, frame)) show(tj, frame, lcd), more++;
  printf("sharp after %d more frames\n", more);

  savePng(out + "/test-picture.png", SCREEN_W, SCREEN_H, [&](int x, int y) { return moving[y * SCREEN_W + x]; });
  // The same part of both, 4 times larger
  const int bx = 400 + (int)(300 * sin(LAST * .05)) - 50, by = 330;
  savePng(out + "/moving-and-still.png", 800, 400, [&](int x, int y) -> uint32_t {
    if (x >= 396 && x < 404) return 0x808080;
    const Pixels& from = x < 396 ? moving : lcd;
    return from[(by + y / 4) * SCREEN_W + bx + (x < 396 ? x : x - 404) / 4];
  });
}

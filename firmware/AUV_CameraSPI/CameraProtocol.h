#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Pure parsing helpers shared by firmware and host regression tests.
namespace AuvCameraProtocol {
enum class Mode : uint8_t { unavailable, qvga, vga, svga, xga, sxga, uxga };

inline const char *modeName(Mode mode) {
  switch (mode) {
    case Mode::qvga: return "qvga";
    case Mode::vga: return "vga";
    case Mode::svga: return "svga";
    case Mode::xga: return "xga";
    case Mode::sxga: return "sxga";
    case Mode::uxga: return "uxga";
    default: return "unavailable";
  }
}

inline Mode parseMode(const char *value) {
  for (uint8_t n = 1; n <= static_cast<uint8_t>(Mode::uxga); ++n) {
    const Mode mode = static_cast<Mode>(n);
    if (strcmp(value, modeName(mode)) == 0) return mode;
  }
  return Mode::unavailable;
}

inline uint16_t width(Mode mode) {
  switch (mode) {
    case Mode::qvga: return 320;
    case Mode::vga: return 640;
    case Mode::svga: return 800;
    case Mode::xga: return 1024;
    case Mode::sxga: return 1280;
    case Mode::uxga: return 1600;
    default: return 0;
  }
}

inline uint16_t height(Mode mode) {
  switch (mode) {
    case Mode::qvga: return 240;
    case Mode::vga: return 480;
    case Mode::svga: return 600;
    case Mode::xga: return 768;
    case Mode::sxga: return 1024;
    case Mode::uxga: return 1200;
    default: return 0;
  }
}

struct Request {
  bool hasMode = false, hasQuality = false, hasLamp = false;
  Mode mode = Mode::unavailable;
  uint8_t quality = 0;
  bool lamp = false;
};

// ASCII query only. Reject unknown/duplicate fields, blank values, signs,
// decimals, percent escapes and coercions. Missing quality is never read as 0.
inline bool parseQuery(const char *query, Request &out) {
  out = Request{};
  if (!query || !*query || strlen(query) >= 80) return false;
  const char *cursor = query;
  while (*cursor) {
    const char *end = strchr(cursor, '&');
    if (!end) end = cursor + strlen(cursor);
    const char *equals = static_cast<const char *>(memchr(cursor, '=', end - cursor));
    if (!equals || equals == cursor || equals + 1 == end) return false;
    const size_t keyLength = equals - cursor;
    const char *value = equals + 1;
    const size_t valueLength = end - value;
    if (keyLength == 4 && memcmp(cursor, "mode", 4) == 0) {
      if (out.hasMode || valueLength > 4) return false;
      char name[5] = {};
      memcpy(name, value, valueLength);
      out.mode = parseMode(name);
      if (out.mode == Mode::unavailable) return false;
      out.hasMode = true;
    } else if (keyLength == 7 && memcmp(cursor, "quality", 7) == 0) {
      if (out.hasQuality || valueLength != 2 ||
          value[0] < '0' || value[0] > '9' || value[1] < '0' || value[1] > '9') return false;
      const int quality = (value[0] - '0') * 10 + value[1] - '0';
      if (quality < 10 || quality > 30) return false;
      out.quality = static_cast<uint8_t>(quality);
      out.hasQuality = true;
    } else if (keyLength == 4 && memcmp(cursor, "lamp", 4) == 0) {
      if (out.hasLamp || valueLength != 1 || (value[0] != '0' && value[0] != '1')) return false;
      out.lamp = value[0] == '1';
      out.hasLamp = true;
    } else {
      return false;
    }
    if (!*end) break;
    cursor = end + 1;
    if (!*cursor) return false;
  }
  return out.hasMode || out.hasQuality || out.hasLamp;
}

// Camera fb->width/height are copied from sensor.status, even for an old queued
// frame. Read the JPEG SOF instead. Bound header traversal to 64 KiB and require
// SOI/EOI; this validates dimensions/framing, not every compressed image byte.
inline bool jpegDimensions(const uint8_t *bytes, size_t count, uint16_t &w, uint16_t &h) {
  w = h = 0;
  if (!bytes || count < 12 || bytes[0] != 0xff || bytes[1] != 0xd8 ||
      bytes[count - 2] != 0xff || bytes[count - 1] != 0xd9) return false;
  const size_t limit = count < 65536 ? count : 65536;
  size_t position = 2;
  while (position + 3 < limit) {
    if (bytes[position++] != 0xff) return false;
    while (position < limit && bytes[position] == 0xff) ++position;
    if (position >= limit) return false;
    const uint8_t marker = bytes[position++];
    if (marker == 0xda || marker == 0xd9 || marker == 0x00) return false;
    if (marker == 0xd8 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) continue;
    if (position + 2 > limit) return false;
    const size_t length = (static_cast<size_t>(bytes[position]) << 8) | bytes[position + 1];
    if (length < 2 || length > limit - position) return false;
    if (marker == 0xc0 || marker == 0xc1 || marker == 0xc2) {
      if (length < 8) return false;
      const uint8_t components = bytes[position + 7];
      if (components < 1 || components > 4 || length != 8 + 3 * static_cast<size_t>(components) ||
          position + length > count - 2) return false;
      h = (static_cast<uint16_t>(bytes[position + 3]) << 8) | bytes[position + 4];
      w = (static_cast<uint16_t>(bytes[position + 5]) << 8) | bytes[position + 6];
      return w != 0 && h != 0;
    }
    position += length;
  }
  return false;
}
}  // namespace AuvCameraProtocol


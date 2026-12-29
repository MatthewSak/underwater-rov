#pragma once
#include <stddef.h>
#include <stdint.h>

namespace BenchFrame {
// No JPEG-sized allocation: check each CRC-checked chunk before forwarding
// it. This checks transfer ordering and JPEG bookends, not JPEG entropy coding.
class Sequence {
 public:
  bool begin(uint32_t id, uint32_t total, uint32_t maximum, bool requireTerminalEOI = true) {
    reset();
    if (!id || total < 4 || total > maximum) return false;
    id_ = id;
    total_ = total;
    requireTerminalEOI_ = requireTerminalEOI;
    return true;
  }
  void reset() { id_ = total_ = offset_ = 0; previous_ = 0; }
  bool accept(uint32_t id, uint32_t total, uint32_t offset,
              const uint8_t *data, size_t count) {
    if (!id_ || id != id_ || total != total_ || offset != offset_ ||
        !data || !count || count > total_ - offset_) return false;
    if (!offset_ && (count < 2 || data[0] != 0xff || data[1] != 0xd8)) return false;
    if (requireTerminalEOI_ && count == total_ - offset_ &&
        ((count == 1 ? previous_ : data[count - 2]) != 0xff || data[count - 1] != 0xd9)) return false;
    previous_ = data[count - 1];
    offset_ += static_cast<uint32_t>(count);
    return true;
  }
  uint32_t offset() const { return offset_; }
  uint32_t total() const { return total_; }
  uint32_t id() const { return id_; }
  bool complete() const { return id_ && offset_ == total_; }
 private:
  uint32_t id_ = 0, total_ = 0, offset_ = 0;
  uint8_t previous_ = 0;
  // False is only for a separate structural JPEG parser. Ordering, frame ID,
  // raw bounds and SOI remain mandatory, even when unused tail bytes are skipped.
  bool requireTerminalEOI_ = true;
};
}

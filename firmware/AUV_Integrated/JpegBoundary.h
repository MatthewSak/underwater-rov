#pragma once
#include <stddef.h>
#include <stdint.h>

// Allocation-free marker parser for one non-hierarchical JPEG image. This
// finds the FIRST structural EOI, ignoring marker-looking bytes inside length-
// delimited APP/COM/table segments and stuffed entropy data. It does not decode
// Huffman/arithmetic data or prove that the image's pixels are valid.
namespace JpegBoundary {
class Parser {
 public:
  enum class Error : uint8_t {
    none, notStarted, argument, limit, truncated, marker, ordering, segment,
    dimensions, unsupported
  };

  // maximumBytes is the advertised raw frame bound, not the expected true JPEG
  // length. Both expected dimensions may be zero to disable the size check.
  bool begin(size_t maximumBytes, uint16_t expectedWidth = 0,
             uint16_t expectedHeight = 0) {
    *this = Parser();
    maximum_ = maximumBytes;
    expectedWidth_ = expectedWidth;
    expectedHeight_ = expectedHeight;
    if (maximumBytes < 4 || (!expectedWidth != !expectedHeight)) {
      fail(Error::argument);
      return false;
    }
    error_ = Error::none;
    state_ = State::soiPrefix;
    return true;
  }

  // Returns bytes consumed FROM THIS CALL, including the EOI when found. Any
  // bytes after that EOI are deliberately untouched, even if count > the cap.
  // On error the offending byte may have been consumed: do not forward this
  // call's prefix unless error() is false. Empty calls are harmless.
  size_t feed(const uint8_t *data, size_t count) {
    if (done() || error()) return 0;
    if (!data && count) { fail(Error::argument); return 0; }
    size_t used = 0;
    while (used < count && !done() && !error()) {
      if (bytes_ == maximum_) { fail(Error::limit); break; }
      const uint8_t value = data[used++];
      ++bytes_;
      accept(value);
    }
    if (!done() && !error() && bytes_ == maximum_) fail(Error::limit);
    return used;
  }

  // Call if the source ends. A prefix without EOI is never a complete image.
  bool finish() {
    if (!done() && !error()) fail(Error::truncated);
    return done() && !error();
  }
  bool done() const { return state_ == State::complete; }
  bool error() const { return error_ != Error::none; }
  Error errorCode() const { return error_; }
  size_t bytes() const { return bytes_; }
  uint16_t width() const { return width_; }
  uint16_t height() const { return height_; }

 private:
  enum class State : uint8_t {
    idle, soiPrefix, soiCode, markerPrefix, markerCode, lengthHigh, lengthLow,
    payload, entropy, entropyCode, complete, failed
  };
  State state_ = State::idle;
  Error error_ = Error::notStarted;
  size_t maximum_ = 0, bytes_ = 0;
  uint16_t expectedWidth_ = 0, expectedHeight_ = 0, width_ = 0, height_ = 0;
  uint16_t segmentLength_ = 0, remaining_ = 0, payloadIndex_ = 0;
  uint16_t restartInterval_ = 0;
  uint8_t marker_ = 0, components_ = 0, restartNext_ = 0;
  uint8_t componentIds_[4] = {};
  // Largest inspected segment: SOF payload = 6 + 3*4. Other payloads skip
  // without copying. No buffer is sized from untrusted image lengths.
  uint8_t fields_[18] = {};
  bool sawSof_ = false, sawScan_ = false, sawDnl_ = false, scanAfterFirst_ = false;
  bool filledPrefix_ = false;

  void fail(Error value) { error_ = value; state_ = State::failed; }
  static uint16_t be16(const uint8_t *p) {
    return uint16_t((uint16_t(p[0]) << 8) | p[1]);
  }
  static bool sof(uint8_t marker) {
    // Sequential/progressive/lossless Huffman or arithmetic. Differential
    // frames require hierarchical syntax, which this camera does not emit.
    return marker == 0xc0 || marker == 0xc1 || marker == 0xc2 || marker == 0xc3 ||
           marker == 0xc9 || marker == 0xca || marker == 0xcb;
  }
  static bool hasKnownLength(uint8_t marker) {
    return sof(marker) || marker == 0xc4 || marker == 0xcc ||
           marker == 0xda || marker == 0xdb || marker == 0xdc || marker == 0xdd ||
           (marker >= 0xe0 && marker <= 0xef) || marker == 0xfe;
  }
  bool inspectPayload() const {
    return sof(marker_) || marker_ == 0xda || marker_ == 0xdc || marker_ == 0xdd;
  }

  void accept(uint8_t value) {
    switch (state_) {
      case State::soiPrefix:
        if (value != 0xff) fail(Error::marker); else state_ = State::soiCode;
        break;
      case State::soiCode:
        if (value != 0xd8) fail(Error::ordering); else state_ = State::markerPrefix;
        break;
      case State::markerPrefix:
        if (value != 0xff) fail(Error::marker);
        else { filledPrefix_ = false; state_ = State::markerCode; }
        break;
      case State::markerCode:
        if (value == 0xff) filledPrefix_ = true;
        else marker(value, false);
        break;
      case State::lengthHigh:
        segmentLength_ = uint16_t(value) << 8;
        state_ = State::lengthLow;
        break;
      case State::lengthLow:
        segmentLength_ |= value;
        if (segmentLength_ < 2) { fail(Error::segment); break; }
        remaining_ = uint16_t(segmentLength_ - 2);
        payloadIndex_ = 0;
        if (remaining_ > maximum_ - bytes_) { fail(Error::limit); break; }
        if ((sof(marker_) && (remaining_ < 9 || remaining_ > sizeof fields_)) ||
            (marker_ == 0xda && (remaining_ < 6 || remaining_ > 12)) ||
            ((marker_ == 0xdc || marker_ == 0xdd) && remaining_ != 2)) {
          fail(Error::segment); break;
        }
        if (!remaining_) endSegment(); else state_ = State::payload;
        break;
      case State::payload:
        if (inspectPayload()) fields_[payloadIndex_] = value;
        ++payloadIndex_;
        if (!--remaining_) endSegment();
        break;
      case State::entropy:
        if (value == 0xff) { filledPrefix_ = false; state_ = State::entropyCode; }
        break;
      case State::entropyCode:
        if (value == 0xff) filledPrefix_ = true;
        else marker(value, true);
        break;
      default: fail(Error::ordering); break;
    }
  }

  void marker(uint8_t value, bool inScan) {
    if (value == 0x00) {
      if (!inScan || filledPrefix_) fail(Error::marker);
      else state_ = State::entropy;
      return;
    }
    if (value >= 0xd0 && value <= 0xd7) {
      if (!inScan || !restartInterval_ || value != uint8_t(0xd0 + restartNext_))
        fail(Error::ordering);
      else { restartNext_ = uint8_t((restartNext_ + 1) & 7); state_ = State::entropy; }
      return;
    }
    if (value == 0x01) { // TEM is standalone (arithmetic entropy coding).
      state_ = inScan ? State::entropy : State::markerPrefix;
      return;
    }
    if (value == 0xd9) {
      if (!sawSof_ || !sawScan_ || !height_) fail(Error::ordering);
      else if (expectedHeight_ && height_ != expectedHeight_) fail(Error::dimensions);
      else state_ = State::complete;
      return;
    }
    if (value == 0xd8) { fail(Error::ordering); return; }
    if (!hasKnownLength(value)) { fail(Error::unsupported); return; }
    if (sof(value) && (sawSof_ || sawScan_)) { fail(Error::ordering); return; }
    if (value == 0xda && !sawSof_) { fail(Error::ordering); return; }
    if (value == 0xdc && (!inScan || !sawScan_ || scanAfterFirst_ || sawDnl_)) {
      fail(Error::ordering); return;
    }
    marker_ = value;
    state_ = State::lengthHigh;
  }

  void endSegment() {
    if (sof(marker_)) {
      components_ = fields_[5];
      if (!components_ || components_ > 4 || segmentLength_ != 8 + 3 * components_ || !fields_[0]) {
        fail(Error::segment); return;
      }
      height_ = be16(fields_ + 1);
      width_ = be16(fields_ + 3);
      // DNL may define OR redefine height after the first scan. Check the
      // final height at DNL/EOI, not prematurely against SOF's provisional Y.
      if (!width_ || (expectedWidth_ && width_ != expectedWidth_)) { fail(Error::dimensions); return; }
      for (uint8_t n = 0; n < components_; ++n) {
        const uint8_t id = fields_[6 + 3 * n], sampling = fields_[7 + 3 * n];
        if (!(sampling >> 4) || (sampling >> 4) > 4 || !(sampling & 15) ||
            (sampling & 15) > 4 || fields_[8 + 3 * n] > 3) { fail(Error::segment); return; }
        for (uint8_t earlier = 0; earlier < n; ++earlier)
          if (componentIds_[earlier] == id) { fail(Error::segment); return; }
        componentIds_[n] = id;
      }
      sawSof_ = true;
    } else if (marker_ == 0xda) {
      const uint8_t count = fields_[0];
      if (!count || count > components_ || count > 4 || segmentLength_ != 6 + 2 * count) {
        fail(Error::segment); return;
      }
      for (uint8_t n = 0; n < count; ++n) {
        const uint8_t id = fields_[1 + 2 * n], tables = fields_[2 + 2 * n];
        bool found = false;
        for (uint8_t c = 0; c < components_; ++c) if (componentIds_[c] == id) found = true;
        if (!found || (tables >> 4) > 3 || (tables & 15) > 3) { fail(Error::segment); return; }
        for (uint8_t earlier = 0; earlier < n; ++earlier)
          if (fields_[1 + 2 * earlier] == id) { fail(Error::segment); return; }
      }
      scanAfterFirst_ = sawScan_;
      sawScan_ = true;
      restartNext_ = 0;
      state_ = State::entropy;
      return;
    } else if (marker_ == 0xdc) {
      height_ = be16(fields_);
      if (!height_ || (expectedHeight_ && height_ != expectedHeight_)) { fail(Error::dimensions); return; }
      sawDnl_ = true;
      // DNL ends the first scan (T.81 B.2.5); more entropy needs another SOS.
      state_ = State::markerPrefix;
      return;
    } else if (marker_ == 0xdd) {
      restartInterval_ = be16(fields_);
    }
    state_ = State::markerPrefix;
  }
};
} // namespace JpegBoundary

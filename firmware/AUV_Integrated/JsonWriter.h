#pragma once
#include <math.h>
#include <stdarg.h>
#include <stdio.h>

// Fixed-size writer. Never send a truncated JSON document.
class JsonWriter {
 public:
  JsonWriter(char *buffer, size_t capacity) : buffer_(buffer), capacity_(capacity) {
    ok_ = buffer_ && capacity_;
    if (ok_) buffer_[0] = '\0';
  }
#if defined(__GNUC__) || defined(__clang__)
  __attribute__((format(printf, 2, 3)))
#endif
  void add(const char *format, ...) {
    if (!ok_) return;
    va_list args;
    va_start(args, format);
    const int count = vsnprintf(buffer_ + used_, capacity_ - used_, format, args);
    va_end(args);
    if (count < 0 || static_cast<size_t>(count) >= capacity_ - used_) { ok_ = false; return; }
    used_ += static_cast<size_t>(count);
  }
  void number(bool valid, float value) {
    if (!valid || !isfinite(value)) add("null");
    else add("%.5f", double(value));
  }
  bool ok() const { return ok_; }
  size_t size() const { return used_; }
 private:
  char *buffer_;
  size_t capacity_, used_ = 0;
  bool ok_ = true;
};

#include "src/util/coding.h"

namespace minilsm {

void PutFixed32(std::string* dst, uint32_t value) {
  char buf[sizeof(uint32_t)];
  EncodeFixed32(buf, value);
  dst->append(buf, sizeof(buf));
}

void PutFixed64(std::string* dst, uint64_t value) {
  char buf[sizeof(uint64_t)];
  EncodeFixed64(buf, value);
  dst->append(buf, sizeof(buf));
}

char* EncodeVarint32(char* dst, uint32_t v) {
  auto* ptr = reinterpret_cast<uint8_t*>(dst);
  while (v >= 128) {
    *(ptr++) = static_cast<uint8_t>((v & 0x7F) | 0x80);
    v >>= 7;
  }
  *(ptr++) = static_cast<uint8_t>(v);
  return reinterpret_cast<char*>(ptr);
}

char* EncodeVarint64(char* dst, uint64_t v) {
  auto* ptr = reinterpret_cast<uint8_t*>(dst);
  while (v >= 128) {
    *(ptr++) = static_cast<uint8_t>((v & 0x7F) | 0x80);
    v >>= 7;
  }
  *(ptr++) = static_cast<uint8_t>(v);
  return reinterpret_cast<char*>(ptr);
}

void PutVarint32(std::string* dst, uint32_t value) {
  char buf[kMaxVarint32Length];
  char* end = EncodeVarint32(buf, value);
  dst->append(buf, end - buf);
}

void PutVarint64(std::string* dst, uint64_t value) {
  char buf[kMaxVarint64Length];
  char* end = EncodeVarint64(buf, value);
  dst->append(buf, end - buf);
}

const char* GetVarint32Ptr(const char* p, const char* limit, uint32_t* value) {
  if (p >= limit) {
    return nullptr;
  }

  uint32_t result = 0;
  for (uint32_t shift = 0; shift <= 28; shift += 7) {
    if (p >= limit) {
      return nullptr;
    }
    uint32_t b = static_cast<uint8_t>(*p++);
    if (shift == 28) {
      // Final 5th byte must terminate, have no upper overflow bits, and be non-zero.
      if ((b & 0x80) || (b & 0x70) || b == 0) {
        return nullptr;
      }
      result |= (b << shift);
      *value = result;
      return p;
    }

    result |= ((b & 0x7F) << shift);
    if ((b & 0x80) == 0) {
      if (shift > 0 && b == 0) {
        return nullptr;  // Non-minimal multi-byte encoding
      }
      *value = result;
      return p;
    }
  }

  return nullptr;
}

const char* GetVarint64Ptr(const char* p, const char* limit, uint64_t* value) {
  if (p >= limit) {
    return nullptr;
  }

  uint64_t result = 0;
  for (uint32_t shift = 0; shift <= 63; shift += 7) {
    if (p >= limit) {
      return nullptr;
    }
    uint64_t b = static_cast<uint8_t>(*p++);
    if (shift == 63) {
      // Final 10th byte: only bit 0 is valid for 64 bits; must terminate and be non-zero.
      if ((b & 0x80) || (b & 0x7E) || b == 0) {
        return nullptr;
      }
      result |= (b << shift);
      *value = result;
      return p;
    }

    result |= ((b & 0x7F) << shift);
    if ((b & 0x80) == 0) {
      if (shift > 0 && b == 0) {
        return nullptr;  // Non-minimal multi-byte encoding
      }
      *value = result;
      return p;
    }
  }

  return nullptr;
}

bool GetVarint32(std::string_view* input, uint32_t* value) {
  const char* p = input->data();
  const char* limit = p + input->size();
  const char* q = GetVarint32Ptr(p, limit, value);
  if (q == nullptr) {
    return false;
  }
  input->remove_prefix(q - p);
  return true;
}

bool GetVarint64(std::string_view* input, uint64_t* value) {
  const char* p = input->data();
  const char* limit = p + input->size();
  const char* q = GetVarint64Ptr(p, limit, value);
  if (q == nullptr) {
    return false;
  }
  input->remove_prefix(q - p);
  return true;
}

}  // namespace minilsm

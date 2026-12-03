#pragma once

#include <cstdint>
#include <cstring>
#include <string_view>

#include "../sdk/dessen_abi.h"

namespace dessen::netbatch {

// Plan fields and result lengths are little-endian. HTTP status and header
// length inside each successful response retain the net_request format.
inline uint32_t read32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline void write32(uint8_t* p, uint32_t n) {
  for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(n >> (8 * i));
}

struct Entry {
  std::string_view head;
  uint32_t bodyOffset = 0, bodySize = 0, responseCap = 0;
};

struct Plan {
  Entry entries[DSN_BATCH_MAX_REQUESTS];
  uint32_t count = 0, responseCap = 0;

  bool parse(const uint8_t* data, uint32_t size, uint32_t bodySize, uint32_t outCap) {
    count = responseCap = 0;
    if (!data || size < 4 || size > DSN_BATCH_MAX_PLAN || bodySize > DSN_BATCH_MAX_BODY ||
        outCap > DSN_BATCH_MAX_RESPONSE) return false;
    const uint32_t n = read32(data);
    if (!n || n > DSN_BATCH_MAX_REQUESTS || outCap < 4 * n + 4) return false;
    uint32_t pos = 4;
    for (uint32_t i = 0; i < n; ++i) {
      if (size - pos < 16) return false;
      const uint32_t headSize = read32(data + pos), offset = read32(data + pos + 4);
      const uint32_t len = read32(data + pos + 8), cap = read32(data + pos + 12);
      pos += 16;
      if (!headSize || headSize > size - pos || offset > bodySize || len > bodySize - offset ||
          cap < 4 || cap > outCap - 4 * n || std::memchr(data + pos, 0, headSize)) return false;
      entries[i] = {std::string_view(reinterpret_cast<const char*>(data + pos), headSize), offset, len, cap};
      pos += headSize;
    }
    if (pos != size) return false;
    count = n;
    responseCap = outCap;
    return true;
  }
};

// Call only after validating every entry and staging any aliased inputs.
// Each record is i32 length followed, for nonnegative lengths, by the usual
// four-byte HTTP prefix, headers and body. Negative records have no payload.
// Reserve space for every remaining result; never send a request whose full
// declared response cannot fit. Stop after failure, cancellation or no space.
template <typename Execute, typename Cancelled>
int execute(const Plan& plan, uint8_t* out, Execute&& request, Cancelled&& cancelled) {
  if (!out || !plan.count) return DSN_ERR_INVALID;
  uint32_t used = 0;
  bool stopped = false;
  for (uint32_t i = 0; i < plan.count; ++i) {
    const auto& entry = plan.entries[i];
    auto* slot = out + used;
    const uint32_t reserved = 4 * (plan.count - i);
    const bool noSpace = entry.responseCap > plan.responseCap - used - reserved;
    const bool cancelledNow = cancelled();
    if (stopped || cancelledNow || noSpace) {
      const int error = !stopped && !cancelledNow && noSpace ? DSN_BATCH_NO_SPACE : DSN_BATCH_SKIPPED;
      write32(slot, static_cast<uint32_t>(error));
      used += 4;
      stopped = true;
      continue;
    }
    // Clear the HTTP prefix in case the transport returns no response.
    std::memset(slot + 4, 0, 4);
    int result = request(entry, slot + 4);
    uint32_t headers = 0;
    if (result >= 0) {
      headers = (uint32_t(slot[6]) << 8) | slot[7];
      if (headers > entry.responseCap - 4 || uint32_t(result) > entry.responseCap - 4 - headers)
        result = DSN_ERR_TOO_BIG;
    }
    write32(slot, static_cast<uint32_t>(result));
    used += 4;
    if (result < 0) {
      stopped = true;
      continue;
    }
    used += 4 + headers + static_cast<uint32_t>(result);
    const uint16_t status = (uint16_t(slot[4]) << 8) | slot[5];
    if (status < 200 || status >= 300) stopped = true;
  }
  return static_cast<int>(used);
}

// Low-memory hosts stage one completed response at a time. The sink is
// called only after the transport returns, and retains exactly the bytes
// actually produced, not the sum of declared response capacities.
struct StagedResponse {
  int code;
  const uint8_t* data;
  uint32_t size;
};

template <typename Execute, typename Append, typename Cancelled>
int executeStaged(const Plan& plan, Execute&& request, Append&& append, Cancelled&& cancelled) {
  if (!plan.count) return DSN_ERR_INVALID;
  uint32_t used = 0;
  bool stopped = false;
  for (uint32_t i = 0; i < plan.count; ++i) {
    const auto& entry = plan.entries[i];
    const uint32_t reserved = 4 * (plan.count - i);
    const bool noSpace = entry.responseCap > plan.responseCap - used - reserved;
    const bool cancelledNow = cancelled();
    StagedResponse response{DSN_BATCH_SKIPPED, nullptr, 0};
    if (stopped || cancelledNow || noSpace) {
      if (!stopped && !cancelledNow && noSpace) response.code = DSN_BATCH_NO_SPACE;
    } else {
      response = request(entry);
    }
    if (response.code >= 0) {
      if (!response.data || response.size < 4 || response.size > entry.responseCap) {
        response.code = DSN_ERR_TOO_BIG;
      } else {
        const uint32_t headers = (uint32_t(response.data[2]) << 8) | response.data[3];
        if (headers > response.size - 4 || uint32_t(response.code) != response.size - 4 - headers)
          response.code = DSN_ERR_TOO_BIG;
      }
    }
    if (response.code < 0) {
      response.data = nullptr;
      response.size = 0;
      stopped = true;
    } else {
      const uint16_t status = (uint16_t(response.data[0]) << 8) | response.data[1];
      if (status < 200 || status >= 300) stopped = true;
    }
    if (!append(response)) return DSN_ERR_IO;
    used += 4 + response.size;
  }
  return static_cast<int>(used);
}

}  // namespace dessen::netbatch

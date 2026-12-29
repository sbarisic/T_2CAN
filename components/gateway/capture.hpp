#pragma once
#include "gateway.hpp"
#include <algorithm>
#include <cstddef>

namespace gw::capture {
// Wire format v1 is little endian on ESP32-S3 and the Windows host.
enum Flags : uint8_t { BusB = 1, Extended = 2, Remote = 4, Tx = 8, Failed = 16, Gap = 32 };
struct Record {
    uint64_t us;
    uint32_t id;
    uint16_t seq;
    uint8_t dlc, flags;
    uint8_t data[8];
};
struct Header {
    char magic[4] = {'T', '2', 'C', '1'};
    uint16_t size = 64, count = 0;
    uint64_t cursor = 0, lost = 0, us = 0;
    uint32_t boot = 0, state = 0, lostA = 0, lostB = 0, overA = 0, overB = 0, gapsA = 0, gapsB = 0;
};
static_assert(sizeof(Record) == 24 && offsetof(Record, data) == 16 && sizeof(Header) == 64 &&
              offsetof(Header, boot) == 32);
inline Record encode(const Frame &f, uint8_t kind, Time at) {
    Record out{uint64_t(at),
               f.key.id,
               uint16_t(f.seq),
               f.len,
               uint8_t(kind | f.key.bus | (f.key.ext ? Extended : 0) | (f.rtr ? Remote : 0)),
               {}};
    if (!f.rtr && f.len <= 8)
        memcpy(out.data, f.data, f.len);
    return out;
}
struct Filter {
    int bus = -1, id = -1;
    bool matches(const Record &r) const {
        return (bus < 0 || bus == (r.flags & BusB)) && (id < 0 || uint32_t(id) == r.id || (r.flags & Gap));
    }
};
// Producer and consumer hold this lock only for a bounded copy, never during TLS I/O.
template <size_t Capacity> class Buffer {
    std::mutex lock;
    uint64_t next = 0;
    Record records[Capacity];

  public:
    uint64_t head() {
        std::lock_guard<std::mutex> g(lock);
        return next;
    }
    void push(const Record &r) {
        std::lock_guard<std::mutex> g(lock);
        records[next++ % Capacity] = r;
    }
    unsigned read(uint64_t &cursor, uint64_t &lost, Record *out, unsigned limit) {
        std::lock_guard<std::mutex> g(lock);
        if (cursor >= next)
            return 0;
        if (next - cursor > Capacity) {
            lost += next - cursor - Capacity;
            cursor = next - Capacity;
        }
        unsigned slot = cursor % Capacity;
        unsigned n = unsigned(std::min<uint64_t>(next - cursor, std::min<size_t>(limit, Capacity - slot)));
        memcpy(out, records + slot, n * sizeof(Record));
        cursor += n;
        return n;
    }
};
constexpr unsigned Batch = 160;
struct Packet {
    Header header;
    Record records[Batch];
    size_t bytes() const { return sizeof(Header) + header.count * sizeof(Record); }
    template <size_t N> void collect(Buffer<N> &buffer, Filter filter) {
        header.count = 0;
        header.lost = 0;
        // Bound scan time even when a filter excludes all traffic.
        for (int i = 0; i < 16 && header.count < Batch; ++i) {
            auto start = records + header.count;
            unsigned n = buffer.read(header.cursor, header.lost, start, std::min(32u, Batch - header.count));
            if (!n)
                break;
            for (unsigned j = 0; j < n; ++j)
                if (filter.matches(start[j]))
                    records[header.count++] = start[j];
        }
    }
};
static_assert(offsetof(Packet, records) == 64);
} // namespace gw::capture

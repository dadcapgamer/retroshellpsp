/** Rewind history: a ring of save-state snapshots kept in one fixed block.
 *
 * The newest snapshot is held whole. Each older one is stored as the XOR
 * difference to the snapshot after it, with runs of unchanged 32-bit words
 * collapsed, so a step back is "apply the newest difference to the whole
 * snapshot". Consecutive emulator states differ in a small part of their
 * RAM, so a difference is usually a few percent of a full state and the
 * same memory holds many times more history.
 *
 * Dropping history from the old end costs nothing: no older snapshot is
 * needed to rebuild a newer one. The ring evicts its oldest entries
 * whenever a new difference needs room. A difference is written into room
 * sized from the previous one and redone with worst-case room only if it
 * overflows, so even a ring smaller than one whole state stays useful. If
 * one difference cannot fit at all, the history restarts from that
 * snapshot.
 *
 * Platform-free and allocation-free: the caller hands in the memory (on
 * the PSP, spare arena after the core loaded) and does the core calls.
 *
 *   capture: core.stateSave(buf.scratch(), buf.stateCapacity()) -> commit()
 *   rewind:  stepBack() -> core.stateLoad(buf.current(), buf.currentSize())
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rs::rewind {

class Buffer {
public:
    /* Bytes of `memory` an entry index of `entries` slots costs. */
    static constexpr uint32_t indexBytes(uint32_t entries) {
        return entries * uint32_t(sizeof(Entry));
    }
    /* Worst-case stored size of one difference, header included. */
    static constexpr uint32_t worstEntryBytes(uint32_t stateCapacity) {
        return (roundUp(stateCapacity) / 4u + 2u) * 4u;
    }
    static constexpr uint32_t roundUp(uint32_t n) { return (n + 3u) & ~3u; }

    /* Lays the buffer out inside `memory` (4-byte aligned): two whole
     * states, the entry index, then the ring. Fails, leaving the buffer
     * unusable, unless the ring gets at least `minRingBytes`. */
    bool init(void* memory, uint32_t bytes, uint32_t stateCapacity,
              uint32_t maxEntries, uint32_t minRingBytes = 4096) {
        *this = Buffer();
        if (!memory || !stateCapacity || maxEntries < 2 ||
            (reinterpret_cast<uintptr_t>(memory) & 3u) != 0)
            return false;
        const uint32_t cap = roundUp(stateCapacity);
        const uint64_t fixed = uint64_t(cap) * 2u + indexBytes(maxEntries);
        if (fixed >= bytes) return false;
        const uint32_t ring = uint32_t(bytes - fixed) & ~3u;
        if (ring < minRingBytes || ring < 64u) return false;
        uint8_t* p = static_cast<uint8_t*>(memory);
        m_states[0] = reinterpret_cast<uint32_t*>(p);
        m_states[1] = reinterpret_cast<uint32_t*>(p + cap);
        m_index = reinterpret_cast<Entry*>(p + cap * 2u);
        m_ring = p + fixed;
        m_ringBytes = ring;
        m_cap = cap;
        m_maxEntries = maxEntries;
        clear();
        return true;
    }

    bool valid() const { return m_ring != nullptr; }
    uint32_t stateCapacity() const { return m_cap; }

    /* Forget all history (state load, reset). The next commit starts a new
     * chain. */
    void clear() {
        m_count = 0;
        m_first = 0;
        m_head = 0;
        m_haveCurrent = false;
        m_curSize = 0;
        m_used = 0;
        m_lastBytes = 0;
    }

    /* Where the caller writes a new snapshot before commit(). */
    void* scratch() { return m_states[m_cur ^ 1u]; }

    /* Accepts the snapshot just written to scratch() (`size` bytes, at
     * most stateCapacity()). It becomes the newest; the previous newest is
     * kept as a difference. */
    void commit(uint32_t size) {
        if (!valid() || !size || size > m_cap) return;
        uint32_t* next = m_states[m_cur ^ 1u];
        /* Bytes past `size` are left from older captures; zero them so the
         * differences cover exactly the snapshot. */
        std::memset(reinterpret_cast<uint8_t*>(next) + size, 0, m_cap - size);
        if (m_haveCurrent) pushDifference(next);
        m_cur ^= 1u;
        m_curSize = size;
        m_haveCurrent = true;
    }

    /* Moves current() one snapshot back. With `includeNewest`, the first
     * step of a rewind lands on the newest snapshot itself (the game is
     * usually a few frames past it). Returns false at the oldest snapshot,
     * where current() stays put. */
    bool stepBack(bool includeNewest) {
        if (!m_haveCurrent) return false;
        if (includeNewest) return true;
        if (!m_count) return false;
        const uint32_t slot = (m_first + m_count - 1u) % m_maxEntries;
        const Entry e = m_index[slot];
        applyDifference(m_ring + e.offset, e.bytes);
        m_curSize = e.olderSize;
        m_head = e.offset;
        m_used -= e.bytes;
        m_count--;
        if (!m_count) m_head = 0;
        return true;
    }

    const void* current() const { return m_states[m_cur]; }
    uint32_t currentSize() const { return m_curSize; }
    bool hasCurrent() const { return m_haveCurrent; }
    /* Snapshots reachable by stepBack(false), the newest excluded. */
    uint32_t depth() const { return m_count; }
    uint32_t ringBytes() const { return m_ringBytes; }
    uint32_t usedBytes() const { return m_used; }

private:
    struct Entry {
        uint32_t offset;     /* into m_ring */
        uint32_t bytes;      /* stored size */
        uint32_t olderSize;  /* byte size of the snapshot it rebuilds */
    };

    void evictOldest() {
        m_used -= m_index[m_first].bytes;
        m_first = (m_first + 1u) % m_maxEntries;
        m_count--;
    }
    const Entry& oldest() const { return m_index[m_first]; }

    /* A contiguous run of `need` ring bytes for the next entry, evicting
     * the oldest entries in its way. Entries sit in the ring in age order
     * with at most one wrap, so only ever the oldest can be in the way. */
    uint32_t reserve(uint32_t need) {
        if (m_count == m_maxEntries) evictOldest();
        uint32_t pos = m_head;
        if (pos + need > m_ringBytes) {
            /* Wrap. Entries above the old head are the oldest; they would
             * sit out of order behind the new one, so drop them first. */
            while (m_count && oldest().offset >= m_head) evictOldest();
            pos = 0;
        }
        while (m_count && oldest().offset < pos + need &&
               oldest().offset + oldest().bytes > pos)
            evictOldest();
        if (!m_count) pos = 0, m_head = 0;
        return pos;
    }

    /* Stores current ^ next as runs: [zero words][literal count][literals].
     * Zero runs shorter than three words stay literal, so the encoding is
     * never larger than worstEntryBytes(). */
    void pushDifference(const uint32_t* next) {
        const uint32_t worst = worstEntryBytes(m_cap);
        uint32_t room = m_lastBytes * 2u + 1024u;
        if (room < 4096u) room = 4096u;
        for (int attempt = 0; attempt < 2; attempt++) {
            if (room > worst) room = worst;
            if (room > m_ringBytes) room = m_ringBytes & ~3u;
            const uint32_t pos = reserve(room);
            const uint32_t bytes =
                encode(next, reinterpret_cast<uint32_t*>(m_ring + pos),
                       room / 4u);
            if (bytes != UINT32_MAX) {
                const uint32_t slot = (m_first + m_count) % m_maxEntries;
                m_index[slot] = {pos, bytes, m_curSize};
                m_count++;
                m_used += bytes;
                m_head = pos + bytes;
                m_lastBytes = bytes;
                return;
            }
            room = worst;   /* redo once with room for anything */
        }
        /* Too big for the whole ring: older snapshots chain to the one
         * being replaced, so they all go; history restarts from `next`. */
        m_count = 0;
        m_first = 0;
        m_head = 0;
        m_used = 0;
        m_lastBytes = 0;
    }

    /* Encodes into `out`, at most `limit` words. Returns the bytes written,
     * or UINT32_MAX if they would not fit. */
    uint32_t encode(const uint32_t* next, uint32_t* out,
                    uint32_t limit) const {
        const uint32_t* cur = m_states[m_cur];
        const uint32_t words = m_cap / 4u;
        uint32_t o = 0;
        uint32_t i = 0;
        while (i < words) {
            uint32_t zeros = 0;
            while (i + zeros < words && cur[i + zeros] == next[i + zeros])
                zeros++;
            if (i + zeros == words) break;   /* the rest is unchanged */
            i += zeros;
            /* Literals run until three unchanged words in a row (or the
             * end); shorter unchanged stretches are kept as zero words. */
            const uint32_t start = i;
            while (i < words) {
                if (cur[i] != next[i]) {
                    i++;
                    continue;
                }
                uint32_t run = 0;
                while (run < 3u && i + run < words &&
                       cur[i + run] == next[i + run])
                    run++;
                if (run == 3u || i + run == words) break;
                i += run;
            }
            if (o + 2u + (i - start) > limit) return UINT32_MAX;
            out[o++] = zeros;
            out[o++] = i - start;
            for (uint32_t k = start; k < i; k++) out[o++] = cur[k] ^ next[k];
        }
        return o * 4u;
    }

    void applyDifference(const uint8_t* data, uint32_t bytes) {
        const uint32_t* in = reinterpret_cast<const uint32_t*>(data);
        const uint32_t n = bytes / 4u;
        uint32_t* cur = m_states[m_cur];
        const uint32_t words = m_cap / 4u;
        uint32_t i = 0;
        for (uint32_t r = 0; r + 1u < n;) {
            i += in[r++];
            const uint32_t lits = in[r++];
            for (uint32_t k = 0; k < lits && r < n && i < words; k++)
                cur[i++] ^= in[r++];
        }
    }

    uint32_t* m_states[2] = {nullptr, nullptr};
    uint32_t m_cur = 0;
    Entry* m_index = nullptr;
    uint8_t* m_ring = nullptr;
    uint32_t m_ringBytes = 0;
    uint32_t m_cap = 0;
    uint32_t m_maxEntries = 0;
    uint32_t m_first = 0;      /* oldest entry's slot */
    uint32_t m_count = 0;
    uint32_t m_head = 0;       /* ring offset after the newest entry */
    uint32_t m_used = 0;
    uint32_t m_curSize = 0;
    uint32_t m_lastBytes = 0;  /* size of the newest difference */
    bool m_haveCurrent = false;
};

}  // namespace rs::rewind

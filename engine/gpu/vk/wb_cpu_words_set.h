// Copyright (C) 2026 Sacrappy
// Ported from the idea of Longshot 54877b1a4 (siantm; "RX_VK_WB_CPU_WORDS_FAST": a page-keyed bitset hash for cpu_words), GPL-3.0-or-later;
// written again for this tree's cpu_words (vk_memory.cpp), which keeps its own forgetting rule.
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
#pragma once
// The replay's own CPU-written words (8-byte words by guest address, memory_cpu_owned), cut out of write-back runs (cut_cpu_words). The sorted
// vectors sort and merge every submission's new words and binary-search them per run; this keeps each 4 KB page's words as a 512-bit mask in an
// open-addressed table: a word is one hash probe and one bit, and the words of a run come out in address order, page by page, as the sorted
// form gave them.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace mkwvk {

class CpuWordsSet {
public:
    // (an address inside the 8-byte word: its word is the one set)
    void insert(uint64_t addr) {
        const uint64_t page = addr >> 12;
        Slot* s = find_or_add(page);
        const uint32_t bit = (uint32_t)((addr & 0xfff) >> 3);
        uint64_t& w = s->bits[bit >> 6];
        const uint64_t m = 1ull << (bit & 63);
        if (!(w & m)) w |= m, ++words_;
        if (page < min_page_) min_page_ = page;
        if (page > max_page_) max_page_ = page;
    }
    bool contains(uint64_t addr) const {
        const Slot* s = find(addr >> 12);
        const uint32_t bit = (uint32_t)((addr & 0xfff) >> 3);
        return s && (s->bits[bit >> 6] >> (bit & 63) & 1);
    }
    size_t size() const { return words_; }
    bool empty() const { return words_ == 0; }
    void clear() {
        if (words_ || used_) std::fill(slots_.begin(), slots_.end(), Slot{});   // (Slot has member initialisers: no memset, GCC -Wclass-memaccess)
        words_ = 0, used_ = 0, min_page_ = ~0ull, max_page_ = 0;
    }
    // fn(word address) for each word w with first <= w < last, in address order (first is a multiple of 8)
    template <class Fn>
    void for_each(uint64_t first, uint64_t last, Fn&& fn) const {
        if (!words_ || first >= last) return;
        const uint64_t p0 = first >> 12, p1 = (last - 1) >> 12;
        if (p1 < min_page_ || p0 > max_page_) return;   // (the range's pages hold no word: no probe at all)
        for (uint64_t pg = p0 < min_page_ ? min_page_ : p0, e = p1 > max_page_ ? max_page_ : p1; pg <= e; pg++) {
            const Slot* s = find(pg);
            if (!s) continue;
            for (int k = 0; k < 8; k++) {
                uint64_t bits = s->bits[k];
                while (bits) {
                    const int b = __builtin_ctzll(bits);
                    bits &= bits - 1;
                    const uint64_t a = (pg << 12) | ((uint64_t)(k * 64 + b) << 3);
                    if (a >= first && a < last) fn(a);
                }
            }
        }
    }

private:
    struct Slot {
        uint64_t key = 0;   // (page + 1: 0 is an empty slot)
        uint64_t bits[8] = {};
    };
    static uint64_t hash(uint64_t page) { return (page * 0x9e3779b97f4a7c15ull) >> 20; }
    const Slot* find(uint64_t page) const {
        if (slots_.empty()) return nullptr;
        const size_t mask = slots_.size() - 1;
        for (size_t i = hash(page) & mask;; i = (i + 1) & mask) {
            if (slots_[i].key == page + 1) return &slots_[i];
            if (!slots_[i].key) return nullptr;
        }
    }
    Slot* find_or_add(uint64_t page) {
        if (slots_.empty() || (used_ + 1) * 2 > slots_.size()) grow();
        const size_t mask = slots_.size() - 1;
        for (size_t i = hash(page) & mask;; i = (i + 1) & mask) {
            if (slots_[i].key == page + 1) return &slots_[i];
            if (!slots_[i].key) {
                slots_[i].key = page + 1;
                ++used_;
                return &slots_[i];
            }
        }
    }
    void grow() {
        std::vector<Slot> old;
        old.swap(slots_);
        slots_.assign(old.empty() ? 256 : old.size() * 2, Slot{});
        used_ = 0;
        const size_t mask = slots_.size() - 1;
        for (const Slot& s : old) {
            if (!s.key) continue;
            size_t i = hash(s.key - 1) & mask;
            while (slots_[i].key) i = (i + 1) & mask;
            slots_[i] = s;
            ++used_;
        }
    }
    std::vector<Slot> slots_;
    size_t words_ = 0, used_ = 0;
    uint64_t min_page_ = ~0ull, max_page_ = 0;
};

} // namespace mkwvk

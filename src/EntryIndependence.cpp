// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include "sectioned_zstd/EntryIndependence.h"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "sectioned_zstd/Buffer.h"
#include "sectioned_zstd/FrameBlocks.h"
#include "sectioned_zstd/HandWrittenBlocks.h"

namespace sectioned_zstd {

namespace {
// The transcoder follows RFC 8878 (Zstandard), section 3.1.1.3.2 (the
// sequences section) and 4.1 (FSE), and the conventions of the reference
// implementation for the encoding (`ZSTD_encodeSequences`, `FSE_buildCTable`).

// ---------------------------------------------------------------------------
int highbit(uint64_t v) { return 63 - __builtin_clzll(v); }

// Code tables (RFC 8878, 3.1.1.3.2.1.1).
struct CodeInfo {
  uint32_t base;
  uint8_t bits;
};
constexpr std::array<CodeInfo, 36> llCodes = [] {
  std::array<CodeInfo, 36> t{};
  for (uint32_t i = 0; i < 16; ++i) t[i] = {i, 0};
  const uint32_t b[20] = {16,   18,   20,   22,    24,    28,   32,
                          40,   48,   64,   128,   256,   512,  1024,
                          2048, 4096, 8192, 16384, 32768, 65536};
  const uint8_t n[20] = {1, 1, 1, 1,  2,  2,  3,  3,  4,  6,
                         7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  for (int i = 0; i < 20; ++i) t[16 + i] = {b[i], n[i]};
  return t;
}();
// Match lengths minus 3.
constexpr std::array<CodeInfo, 53> mlCodes = [] {
  std::array<CodeInfo, 53> t{};
  for (uint32_t i = 0; i < 32; ++i) t[i] = {i, 0};
  const uint32_t b[21] = {32,   34,   36,   38,   40,    44,    48,
                          56,   64,   80,   96,   128,   256,   512,
                          1024, 2048, 4096, 8192, 16384, 32768, 65536};
  const uint8_t n[21] = {1, 1, 1, 1,  2,  2,  3,  3,  4,  4, 5,
                         7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  for (int i = 0; i < 21; ++i) t[32 + i] = {b[i], n[i]};
  return t;
}();

constexpr int maxLL = 35, maxML = 52, maxOF = 31;
constexpr int maxAccuracyLog[3] = {9, 8, 9};  // LL, OF, ML
constexpr int maxSymbol[3] = {maxLL, maxOF, maxML};
constexpr int16_t llDefault[36] = {4, 3, 2, 2, 2, 2, 2, 2, 2,  2,  2,  2,
                                   2, 1, 1, 1, 2, 2, 2, 2, 2,  2,  2,  2,
                                   2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
constexpr int16_t mlDefault[53] = {
    1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1,  1,  1,  1,  1,  1,  1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,  1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};
constexpr int16_t ofDefault[29] = {1, 1, 1, 1, 1,  1,  2,  2,  2, 1,
                                   1, 1, 1, 1, 1,  1,  1,  1,  1, 1,
                                   1, 1, 1, 1, -1, -1, -1, -1, -1};

// ---------------------------------------------------------------------------
// An FSE table for decoding and encoding (or an RLE "table").
struct FseTable {
  bool rle = false;
  uint8_t rleSymbol = 0;
  int al = 0;
  std::vector<int16_t> norm;
  // Decoding.
  std::vector<uint8_t> dSymbol, dBits;
  std::vector<uint16_t> dBase;
  // Encoding.
  std::vector<uint16_t> stateTable;
  std::vector<int32_t> deltaNbBits, deltaFindState;

  bool operator==(const FseTable& o) const {
    return rle == o.rle &&
           (rle ? rleSymbol == o.rleSymbol : (al == o.al && norm == o.norm));
  }
  bool canEncode(uint8_t s) const {
    if (rle) return s == rleSymbol;
    return s < norm.size() && norm[s] != 0;
  }

  static FseTable makeRle(uint8_t s) {
    FseTable t;
    t.rle = true;
    t.rleSymbol = s;
    return t;
  }
  static FseTable make(int al, const int16_t* n, size_t count) {
    FseTable t;
    t.al = al;
    t.norm.assign(n, n + count);
    t.buildDecode();
    t.buildEncode();
    return t;
  }
  void build() { buildDecode(); }
  // The spread of the symbols over the states.
  std::vector<uint8_t> spreadSymbols() const {
    const uint32_t size = 1u << al;
    const size_t numSymbols = norm.size();
    std::vector<uint8_t> spread(size);
    uint32_t high = size - 1;
    for (size_t s = 0; s < numSymbols; ++s) {
      if (norm[s] == -1) spread[high--] = static_cast<uint8_t>(s);
    }
    const uint32_t step = (size >> 1) + (size >> 3) + 3, mask = size - 1;
    uint32_t pos = 0;
    for (size_t s = 0; s < numSymbols; ++s) {
      for (int i = 0; i < norm[s]; ++i) {
        spread[pos] = static_cast<uint8_t>(s);
        do {
          pos = (pos + step) & mask;
        } while (pos > high);
      }
    }
    return spread;
  }
  void buildDecode() {
    const uint32_t size = 1u << al;
    const size_t numSymbols = norm.size();
    auto spread = spreadSymbols();
    // Decoding table.
    std::vector<uint32_t> next(numSymbols);
    for (size_t s = 0; s < numSymbols; ++s)
      next[s] = norm[s] == -1 ? 1 : (norm[s] > 0 ? norm[s] : 0);
    dSymbol.resize(size);
    dBits.resize(size);
    dBase.resize(size);
    for (uint32_t u = 0; u < size; ++u) {
      uint8_t s = spread[u];
      uint32_t ns = next[s]++;
      int nb = al - highbit(ns);
      dSymbol[u] = s;
      dBits[u] = static_cast<uint8_t>(nb);
      dBase[u] = static_cast<uint16_t>((ns << nb) - size);
    }
  }
  void buildEncode() {
    if (rle || !stateTable.empty()) return;
    const uint32_t size = 1u << al;
    const size_t numSymbols = norm.size();
    auto spread = spreadSymbols();
    // Encoding table.
    std::vector<uint32_t> cumul(numSymbols + 1);
    for (size_t s = 0; s < numSymbols; ++s) {
      cumul[s + 1] =
          cumul[s] + (norm[s] == -1 ? 1 : (norm[s] > 0 ? norm[s] : 0));
    }
    stateTable.resize(size);
    std::vector<uint32_t> c(cumul.begin(), cumul.end() - 1);
    for (uint32_t u = 0; u < size; ++u)
      stateTable[c[spread[u]]++] = static_cast<uint16_t>(size + u);
    deltaNbBits.assign(numSymbols, 0);
    deltaFindState.assign(numSymbols, 0);
    uint32_t total = 0;
    for (size_t s = 0; s < numSymbols; ++s) {
      int n = norm[s];
      if (n == 0) {
        deltaNbBits[s] = ((al + 1) << 16) - static_cast<int32_t>(size);
      } else if (n == -1 || n == 1) {
        deltaNbBits[s] = (al << 16) - static_cast<int32_t>(size);
        deltaFindState[s] = static_cast<int32_t>(total) - 1;
        total += 1;
      } else {
        int maxBitsOut = al - highbit(static_cast<uint32_t>(n - 1));
        uint32_t minStatePlus = static_cast<uint32_t>(n) << maxBitsOut;
        deltaNbBits[s] =
            (maxBitsOut << 16) - static_cast<int32_t>(minStatePlus);
        deltaFindState[s] = static_cast<int32_t>(total) - n;
        total += static_cast<uint32_t>(n);
      }
    }
  }
};

const FseTable& defaultTable(int stream) {
  static const FseTable tables[3] = {FseTable::make(6, llDefault, 36),
                                     FseTable::make(5, ofDefault, 29),
                                     FseTable::make(6, mlDefault, 53)};
  return tables[stream];
}

// Read an FSE table description (RFC 8878, 4.1.1). Return the number of bytes
// read, or 0 on error.
size_t readNCount(const uint8_t* src, size_t srcSize, int maxSym, int maxAl,
                  FseTable& out) {
  uint64_t bitPos = 0;
  auto peek = [&](int n) -> uint32_t {  // little-endian bits from bitPos
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) {
      uint64_t p = bitPos + i;
      if ((p >> 3) >= srcSize) return 0xFFFFFFFFu;
      v |= static_cast<uint32_t>((src[p >> 3] >> (p & 7)) & 1) << i;
    }
    return v;
  };
  if (srcSize < 1) return 0;
  int al = static_cast<int>(peek(4)) + 5;
  bitPos += 4;
  if (al > maxAl) return 0;
  int32_t remaining = (1 << al) + 1;
  int32_t threshold = 1 << al;
  int nbBits = al + 1;
  std::vector<int16_t> norm;
  bool previous0 = false;
  while (remaining > 1) {
    if (previous0) {
      for (;;) {
        uint32_t r = peek(2);
        if (r == 0xFFFFFFFFu) return 0;
        bitPos += 2;
        for (uint32_t i = 0; i < r; ++i) norm.push_back(0);
        if (r != 3) break;
      }
      if (static_cast<int>(norm.size()) > maxSym) return 0;
    }
    int32_t max = (2 * threshold - 1) - remaining;
    uint32_t low = peek(nbBits - 1);
    if (low == 0xFFFFFFFFu) return 0;
    int32_t count;
    if (static_cast<int32_t>(low) < max) {
      count = static_cast<int32_t>(low);
      bitPos += nbBits - 1;
    } else {
      uint32_t full = peek(nbBits);
      if (full == 0xFFFFFFFFu) return 0;
      count = static_cast<int32_t>(full);
      if (count >= threshold) count -= max;
      bitPos += nbBits;
    }
    count--;
    remaining -= count < 0 ? -count : count;
    norm.push_back(static_cast<int16_t>(count));
    if (static_cast<int>(norm.size()) > maxSym + 1) return 0;
    previous0 = count == 0;
    while (remaining < threshold) {
      nbBits--;
      threshold >>= 1;
    }
  }
  if (remaining != 1) return 0;
  out = FseTable{};
  out.al = al;
  out.norm = std::move(norm);
  out.build();
  return static_cast<size_t>((bitPos + 7) >> 3);
}

// Choose the accuracy log like `FSE_optimalTableLog` of ZSTD.
int optimalTableLog(int maxLog, size_t numSymbolsInput, int maxSymbolValue) {
  int maxBitsSrc = highbit(numSymbolsInput - 1) - 2;
  int tableLog = maxLog;
  int minBits = std::min(highbit(numSymbolsInput) + 1,
                         highbit(static_cast<uint64_t>(maxSymbolValue)) + 2);
  if (maxBitsSrc < tableLog) tableLog = maxBitsSrc;
  if (minBits > tableLog) tableLog = minBits;
  return std::clamp(tableLog, 5, maxLog);
}

// A normalized distribution of `counts` (every present symbol gets at least 1)
// with the accuracy log `al`.
std::vector<int16_t> normalize(const std::vector<uint32_t>& counts, int al) {
  uint64_t total = 0;
  int last = -1;
  for (size_t s = 0; s < counts.size(); ++s) {
    total += counts[s];
    if (counts[s]) last = static_cast<int>(s);
  }
  std::vector<int16_t> norm(last + 1, 0);
  const int64_t size = int64_t{1} << al;
  int64_t sum = 0;
  int largest = 0;
  for (int s = 0; s <= last; ++s) {
    if (!counts[s]) continue;
    int64_t v = static_cast<int64_t>(
        (static_cast<double>(counts[s]) * static_cast<double>(size)) /
            static_cast<double>(total) +
        0.5);
    if (v < 1) v = 1;
    norm[s] = static_cast<int16_t>(v);
    sum += v;
    if (counts[s] > counts[largest]) largest = s;
  }
  // Fix the sum: adjust the largest symbols.
  while (sum != size) {
    if (sum < size) {
      norm[largest] += static_cast<int16_t>(size - sum);
      sum = size;
    } else {
      // Take from the symbols with the largest normalized counts.
      int best = -1;
      for (int s = 0; s <= last; ++s) {
        if (norm[s] > 1 && (best < 0 || norm[s] > norm[best])) best = s;
      }
      if (best < 0) return {};
      int64_t take = std::min<int64_t>(sum - size, norm[best] - 1);
      take = std::max<int64_t>(1, std::min<int64_t>(take, norm[best] / 2));
      norm[best] -= static_cast<int16_t>(take);
      sum -= take;
    }
  }
  return norm;
}

// Write an FSE table description (the inverse of `readNCount`).
std::string writeNCount(const std::vector<int16_t>& norm, int al) {
  std::string out;
  uint64_t bits = 0;
  int bitCount = 0;
  auto put = [&](uint64_t v, int n) {
    bits |= v << bitCount;
    bitCount += n;
    while (bitCount >= 8) {
      out.push_back(static_cast<char>(bits & 0xFF));
      bits >>= 8;
      bitCount -= 8;
    }
  };
  put(static_cast<uint64_t>(al - 5), 4);
  int32_t remaining = (1 << al) + 1;
  int32_t threshold = 1 << al;
  int nbBits = al + 1;
  bool previousIs0 = false;
  size_t symbol = 0;
  const size_t alphabet = norm.size();
  while (symbol < alphabet && remaining > 1) {
    if (previousIs0) {
      size_t start = symbol;
      while (symbol < alphabet && norm[symbol] == 0) ++symbol;
      if (symbol == alphabet) break;
      while (symbol >= start + 3) {
        start += 3;
        put(3, 2);
      }
      put(symbol - start, 2);
    }
    int32_t count = norm[symbol++];
    int32_t max = (2 * threshold - 1) - remaining;
    remaining -= count < 0 ? -count : count;
    count++;
    if (count >= threshold) count += max;
    put(static_cast<uint64_t>(count), nbBits - (count < max ? 1 : 0));
    previousIs0 = count == 1;
    while (remaining < threshold) {
      nbBits--;
      threshold >>= 1;
    }
  }
  if (bitCount > 0) out.push_back(static_cast<char>(bits & 0xFF));
  return out;
}

// ---------------------------------------------------------------------------
// Backward bit reader of the sequence bitstream. The stream is copied into a
// buffer with padding, so every read is a single unaligned load.
struct BackwardReader {
  std::vector<uint8_t>& buf;
  uint64_t pos = 0;
  bool error = false;
  static std::vector<uint8_t>& buffer() {
    thread_local std::vector<uint8_t> b;
    return b;
  }
  BackwardReader(const uint8_t* data, size_t size) : buf{buffer()} {
    if (size == 0 || data[size - 1] == 0) {
      error = true;
      return;
    }
    buf.resize(size + 16);
    std::memcpy(buf.data(), data, size);
    std::memset(buf.data() + size, 0, 16);
    pos = (size - 1) * 8 + highbit(data[size - 1]);
  }
  // `k` <= 56.
  uint64_t read(int k) {
    if (static_cast<uint64_t>(k) > pos) {
      error = true;
      pos = 0;
      return 0;
    }
    pos -= k;
    uint64_t v;
    std::memcpy(&v, buf.data() + (pos >> 3), 8);
    v >>= (pos & 7);
    return v & ((uint64_t{1} << k) - 1);
  }
};

struct ForwardWriter {
  std::string out;  // `out.size()` is the capacity, `len` the used bytes
  size_t len = 0;
  uint64_t acc = 0;
  int nb = 0;
  void reserve(size_t n) { out.resize(n + 16); }
  void appendBytes(const char* p, size_t n) {
    if (len + n + 16 > out.size()) out.resize((len + n) * 2 + 16);
    std::memcpy(out.data() + len, p, n);
    len += n;
  }
  // `k` <= 31 (all values of the sequences: states, extra bits).
  void add(uint64_t v, int k) {
    acc |= (v & ((uint64_t{1} << k) - 1)) << nb;
    nb += k;
    if (nb >= 32) {
      if (len + 8 > out.size()) out.resize(len * 2 + 16);
      std::memcpy(out.data() + len, &acc, 4);
      len += 4;
      acc >>= 32;
      nb -= 32;
    }
  }
  std::string close() {
    add(1, 1);
    while (nb > 0) {
      out[len++] = static_cast<char>(acc & 0xFF);
      acc >>= 8;
      nb -= 8;
    }
    out.resize(len);
    return std::move(out);
  }
};

// ---------------------------------------------------------------------------
struct Sequence {
  uint8_t llCode, mlCode, ofCode;
  uint32_t ll, mlBase;  // literal length, match length - 3
  uint32_t offBase;     // as encoded (1-3 repcodes, else offset + 3)
  uint32_t offset;      // the actual offset (from the original history)
  // The reader position and the decoder states before the sequence.
  uint64_t pos;
  uint16_t state[3];
};

struct History {
  uint32_t rep[3] = {1, 4, 8};
  bool inherited[3] = {true, true, true};
  bool operator==(const History& o) const {
    for (int i = 0; i < 3; ++i) {
      if (rep[i] != o.rep[i] || inherited[i] != o.inherited[i]) return false;
    }
    return true;
  }
  bool clean() const { return !inherited[0] && !inherited[1] && !inherited[2]; }
  bool sameValues(const History& o) const {
    return rep[0] == o.rep[0] && rep[1] == o.rep[1] && rep[2] == o.rep[2];
  }
  // Apply an encoded `offBase` (with the literal length `ll`), return the
  // actual offset.
  uint32_t apply(uint32_t offBase, uint32_t ll) {
    if (offBase > 3) {
      push(offBase - 3, false);
      return offBase - 3;
    }
    int idx = static_cast<int>(offBase) - 1 + (ll == 0 ? 1 : 0);
    if (idx == 0) return rep[0];
    uint32_t v = idx == 3 ? rep[0] - 1 : rep[idx];
    bool f = idx == 3 ? inherited[0] : inherited[idx];
    if (idx >= 2) {
      rep[2] = rep[1];
      inherited[2] = inherited[1];
    }
    rep[1] = rep[0];
    inherited[1] = inherited[0];
    rep[0] = v;
    inherited[0] = f;
    return v;
  }
  void push(uint32_t v, bool f) {
    rep[2] = rep[1];
    inherited[2] = inherited[1];
    rep[1] = rep[0];
    inherited[1] = inherited[0];
    rep[0] = v;
    inherited[0] = f;
  }
  // The encoding of `offset` that does not use an inherited slot (like
  // `ZSTD_finalizeOffBase`, but skipping inherited slots).
  uint32_t encode(uint32_t offset, uint32_t ll) const {
    bool ll0 = ll == 0;
    if (!ll0 && offset == rep[0] && !inherited[0]) return 1;
    if (offset == rep[1] && !inherited[1]) return 2 - ll0;
    if (offset == rep[2] && !inherited[2]) return 3 - ll0;
    if (ll0 && offset == rep[0] - 1 && !inherited[0]) return 3;
    return offset + 3;
  }
};

uint8_t ofCodeOf(uint32_t offBase) {
  return static_cast<uint8_t>(highbit(offBase));
}

// ---------------------------------------------------------------------------
// The transcoder.
struct Stats {
  size_t decoded = 0, encoded = 0, fullBlocks = 0, blocksRewritten = 0,
         sequencesChanged = 0, tablesReplaced = 0, failures = 0;
};

// Parse the literals section size. Return 0 on error.
size_t literalsSectionSize(const uint8_t* b, size_t n) {
  if (n < 1) return 0;
  int type = b[0] & 3, sf = (b[0] >> 2) & 3;
  if (type == 0 || type == 1) {
    size_t lh, size;
    if (sf == 0 || sf == 2) {
      lh = 1;
      size = b[0] >> 3;
    } else if (sf == 1) {
      if (n < 2) return 0;
      lh = 2;
      size = (b[0] >> 4) + (static_cast<size_t>(b[1]) << 4);
    } else {
      if (n < 3) return 0;
      lh = 3;
      size = (b[0] >> 4) + (static_cast<size_t>(b[1]) << 4) +
             (static_cast<size_t>(b[2]) << 12);
    }
    size_t total = lh + (type == 0 ? size : 1);
    return total <= n ? total : 0;
  }
  size_t lh = sf <= 1 ? 3 : (sf == 2 ? 4 : 5);
  if (n < lh) return 0;
  uint64_t v = 0;
  std::memcpy(&v, b, lh);
  size_t cSize;
  if (lh == 3)
    cSize = (v >> 14) & 0x3FF;
  else if (lh == 4)
    cSize = v >> 18;
  else
    cSize = (v >> 22) & 0x3FFFF;
  size_t total = lh + cSize;
  return total <= n ? total : 0;
}

// The state of the transcoder across the blocks of a unit.
struct UnitState {
  History original, rewritten;
  bool converged = false;
  // The tables that a repeat mode refers to, in the original and in the
  // rewritten blocks (none before the first table).
  std::optional<FseTable> originalPrev[3], rewrittenPrev[3];
  // True iff the tables that a repeat mode of the next block refers to are
  // the same in the original and in the rewritten blocks.
  bool samePreviousTables() const {
    for (int s = 0; s < 3; ++s) {
      if (originalPrev[s].has_value() != rewrittenPrev[s].has_value())
        return false;
      if (originalPrev[s] && !(*originalPrev[s] == *rewrittenPrev[s]))
        return false;
    }
    return true;
  }
  // True iff the following blocks can stay as they are: the histories have
  // converged, and the tables of a repeat mode are the same.
  bool done() const {
    if (!converged && (!rewritten.clean() || !rewritten.sameValues(original))) {
      return false;
    }
    return samePreviousTables();
  }
};

// Rewrite the content of one compressed block. Return nullopt on failure.
enum class Rewritten { failure, unchanged, rewritten };
// Rewrite the content of one compressed block; append the rewritten content
// to `out` (only for `Rewritten::rewritten`).
Rewritten rewriteBlock(const uint8_t* b, size_t n, UnitState& st, Stats& stats,
                       std::string& out) {
  size_t litSize = literalsSectionSize(b, n);
  if (litSize == 0) return Rewritten::failure;
  const uint8_t* s = b + litSize;
  size_t rest = n - litSize;
  if (rest < 1) return Rewritten::failure;
  uint32_t nbSeq;
  size_t nbSeqBytes;
  if (s[0] < 128) {
    nbSeq = s[0];
    nbSeqBytes = 1;
  } else if (s[0] < 255) {
    if (rest < 2) return Rewritten::failure;
    nbSeq = ((s[0] - 128u) << 8) + s[1];
    nbSeqBytes = 2;
  } else {
    if (rest < 3) return Rewritten::failure;
    nbSeq = s[1] + (static_cast<uint32_t>(s[2]) << 8) + 0x7F00;
    nbSeqBytes = 3;
  }
  if (nbSeq == 0) return Rewritten::unchanged;
  if (rest < nbSeqBytes + 1) return Rewritten::failure;
  const uint8_t modesByte = s[nbSeqBytes];
  int modes[3] = {(modesByte >> 6) & 3, (modesByte >> 4) & 3,
                  (modesByte >> 2) & 3};
  size_t pos = nbSeqBytes + 1;
  // The tables are only referenced (or owned by `owned`), not copied.
  FseTable owned[3];
  const FseTable* tables[3];
  size_t descBegin[3], descSize[3];
  for (int k = 0; k < 3; ++k) {
    descBegin[k] = pos;
    descSize[k] = 0;
    switch (modes[k]) {
      case 0:
        tables[k] = &defaultTable(k);
        break;
      case 1:
        if (pos >= rest || s[pos] > maxSymbol[k]) return Rewritten::failure;
        owned[k] = FseTable::makeRle(s[pos]);
        tables[k] = &owned[k];
        descSize[k] = 1;
        break;
      case 2: {
        size_t r = readNCount(s + pos, rest - pos, maxSymbol[k],
                              maxAccuracyLog[k], owned[k]);
        if (r == 0) return Rewritten::failure;
        tables[k] = &owned[k];
        descSize[k] = r;
        break;
      }
      case 3:
        if (!st.originalPrev[k]) return Rewritten::failure;
        tables[k] = &*st.originalPrev[k];
        break;
    }
    pos += descSize[k];
  }
  const uint8_t* stream = s + pos;
  const size_t streamSize = rest - pos;
  // True iff each repeat mode refers to the same table in the rewritten
  // blocks as in the original ones.
  bool repeatsKept = true;
  for (int k = 0; k < 3; ++k) {
    if (modes[k] == 3) {
      repeatsKept &= st.rewrittenPrev[k].has_value() &&
                     *st.rewrittenPrev[k] == *st.originalPrev[k];
    }
  }
  // Decode the sequences, until the histories have converged.
  std::vector<Sequence> seqs;
  seqs.reserve(64);
  BackwardReader in{stream, streamSize};
  auto initState = [&](const FseTable& t) -> uint32_t {
    return t.rle ? 0 : static_cast<uint32_t>(in.read(t.al));
  };
  auto symbol = [](const FseTable& t, uint32_t state) -> uint8_t {
    return t.rle ? t.rleSymbol : t.dSymbol[state];
  };
  auto update = [&](const FseTable& t, uint32_t& state) {
    if (!t.rle)
      state = t.dBase[state] + static_cast<uint32_t>(in.read(t.dBits[state]));
  };
  uint32_t state[3];
  state[0] = initState(*tables[0]);
  state[1] = initState(*tables[1]);
  state[2] = initState(*tables[2]);
  bool changed = false;
  uint32_t lastChanged = 0;
  // The first sequence whose encoding (and everything after it) is unchanged,
  // with the reader position and the states before it.
  uint32_t convergedAt = nbSeq;
  uint64_t convergedPos = 0;
  uint32_t convergedState[3] = {0, 0, 0};
  for (uint32_t i = 0; i < nbSeq; ++i) {
    Sequence q;
    q.pos = in.pos;
    for (int k = 0; k < 3; ++k) q.state[k] = static_cast<uint16_t>(state[k]);
    q.llCode = symbol(*tables[0], state[0]);
    q.ofCode = symbol(*tables[1], state[1]);
    q.mlCode = symbol(*tables[2], state[2]);
    if (q.llCode > maxLL || q.mlCode > maxML || q.ofCode > maxOF)
      return Rewritten::failure;
    q.offBase = (1u << q.ofCode) + static_cast<uint32_t>(in.read(q.ofCode));
    q.mlBase = mlCodes[q.mlCode].base +
               static_cast<uint32_t>(in.read(mlCodes[q.mlCode].bits));
    q.ll = llCodes[q.llCode].base +
           static_cast<uint32_t>(in.read(llCodes[q.llCode].bits));
    if (i + 1 < nbSeq) {
      update(*tables[0], state[0]);
      update(*tables[2], state[2]);
      update(*tables[1], state[1]);
    }
    if (in.error) return Rewritten::failure;
    q.offset = st.original.apply(q.offBase, q.ll);
    {
      uint32_t nb = st.rewritten.encode(q.offset, q.ll);
      st.rewritten.apply(nb, q.ll);
      if (nb != q.offBase) {
        q.offBase = nb;
        q.ofCode = ofCodeOf(nb);
        changed = true;
        lastChanged = i;
        ++stats.sequencesChanged;
      }
    }
    seqs.push_back(q);
    ++stats.decoded;
    // From here on, every original encoding gives the same offset in the
    // rewritten block (whose decoder history does not depend on the entry).
    if (convergedAt == nbSeq && st.rewritten.clean() &&
        st.rewritten.sameValues(st.original)) {
      st.converged = true;
      if (!changed && repeatsKept) {
        // The tables of this block are now the previous tables of both.
        for (int k = 0; k < 3; ++k) {
          st.originalPrev[k] = *tables[k];
          st.rewrittenPrev[k] = *tables[k];
        }
        // The block and all following blocks stay as they are.
        return Rewritten::unchanged;
      }
      convergedAt = i + 1;
      convergedPos = in.pos;
      for (int k = 0; k < 3; ++k) convergedState[k] = state[k];
      break;
    }
  }
  // Decode the remaining sequences, after the histories have converged (so
  // their encodings stay the same, but the histories still have to follow
  // them for the next block). Return false on a corrupted block.
  auto decodeRest = [&]() {
    for (uint32_t i = static_cast<uint32_t>(seqs.size()); i < nbSeq; ++i) {
      Sequence q;
      q.pos = in.pos;
      for (int k = 0; k < 3; ++k) q.state[k] = static_cast<uint16_t>(state[k]);
      q.llCode = symbol(*tables[0], state[0]);
      q.ofCode = symbol(*tables[1], state[1]);
      q.mlCode = symbol(*tables[2], state[2]);
      if (q.llCode > maxLL || q.mlCode > maxML || q.ofCode > maxOF)
        return false;
      q.offBase = (1u << q.ofCode) + static_cast<uint32_t>(in.read(q.ofCode));
      q.mlBase = mlCodes[q.mlCode].base +
                 static_cast<uint32_t>(in.read(mlCodes[q.mlCode].bits));
      q.ll = llCodes[q.llCode].base +
             static_cast<uint32_t>(in.read(llCodes[q.llCode].bits));
      if (i + 1 < nbSeq) {
        update(*tables[0], state[0]);
        update(*tables[2], state[2]);
        update(*tables[1], state[1]);
      }
      if (in.error) return false;
      q.offset = st.original.apply(q.offBase, q.ll);
      st.rewritten.apply(q.offBase, q.ll);
      seqs.push_back(q);
      ++stats.decoded;
    }
    return true;
  };
  // The tables of the rewritten block: keep them if possible.
  bool keepAll = true;
  int newModes[3];
  const FseTable* newTables[3];
  FseTable newOwned[3];
  std::string newDescriptions[3];
  for (int k = 0; k < 3; ++k) {
    bool keep = true;
    if (k == 1) {
      for (auto& q : seqs) keep &= tables[k]->canEncode(q.ofCode);
    }
    if (modes[k] == 3) {
      keep &= st.rewrittenPrev[k].has_value() &&
              *st.rewrittenPrev[k] == *st.originalPrev[k];
    }
    if (keep) {
      newModes[k] = modes[k];
      newTables[k] = tables[k];
      continue;
    }
    keepAll = false;
    if (seqs.size() < nbSeq) {
      // A new table needs the codes of all sequences: decode the rest.
      convergedAt = nbSeq;
      if (!decodeRest()) return Rewritten::failure;
    }
    std::vector<uint32_t> counts(maxSymbol[k] + 1, 0);
    for (auto& q : seqs)
      ++counts[k == 0 ? q.llCode : (k == 1 ? q.ofCode : q.mlCode)];
    int al = optimalTableLog(maxAccuracyLog[k], nbSeq, maxSymbol[k]);
    auto norm = normalize(counts, al);
    auto costOf = [&](const std::vector<int16_t>& nm, int a) {
      double c = 0;
      for (size_t x = 0; x < counts.size(); ++x) {
        if (!counts[x]) continue;
        if (x >= nm.size() || nm[x] == 0) return 1e300;
        double p = (nm[x] < 0 ? 1.0 : nm[x]) / double(1 << a);
        c += counts[x] * -std::log2(p);
      }
      return c / 8;
    };
    const FseTable& def = defaultTable(k);
    double defaultCost = costOf(def.norm, def.al);
    std::string desc = norm.empty() ? std::string{} : writeNCount(norm, al);
    double customCost =
        norm.empty() ? 1e300
                     : costOf(norm, al) + static_cast<double>(desc.size());
    if (customCost < defaultCost) {
      newModes[k] = 2;
      newOwned[k] = FseTable::make(al, norm.data(), norm.size());
      newTables[k] = &newOwned[k];
      newDescriptions[k] = std::move(desc);
    } else {
      newModes[k] = 0;
      newTables[k] = &def;
    }
    ++stats.tablesReplaced;
  }
  if (keepAll && convergedAt == nbSeq && seqs.size() == nbSeq && changed &&
      lastChanged + 1 < nbSeq) {
    // Not converged, but everything after the last changed sequence is
    // encoded as before.
    if (in.pos != 0) return Rewritten::failure;
    convergedAt = lastChanged + 1;
    convergedPos = seqs[convergedAt].pos;
    for (int k = 0; k < 3; ++k) convergedState[k] = seqs[convergedAt].state[k];
  } else if (!keepAll || convergedAt == nbSeq) {
    // A full re-encoding needs all sequences.
    convergedAt = nbSeq;
    if (!decodeRest()) return Rewritten::failure;
    if (in.pos != 0) return Rewritten::failure;
  }
  // Update the previous tables (only needed until the histories converge).
  for (int k = 0; k < 3; ++k) {
    st.originalPrev[k] = *tables[k];
    st.rewrittenPrev[k] = *newTables[k];
  }
  if (!changed && keepAll) return Rewritten::unchanged;
  // Encode.
  FseTable encodeOwned[3];
  for (int k = 0; k < 3; ++k) {
    if (!newTables[k]->rle && newTables[k]->stateTable.empty()) {
      encodeOwned[k] = *newTables[k];
      encodeOwned[k].buildEncode();
      newTables[k] = &encodeOwned[k];
    }
  }
  ForwardWriter w;
  w.reserve(streamSize + 8 * static_cast<size_t>(nbSeq) + 64);
  uint32_t cs[3] = {0, 0, 0};
  auto initC = [&](int k, uint8_t sym) {
    const FseTable& t = *newTables[k];
    if (t.rle) return;
    int32_t dnb = t.deltaNbBits[sym];
    uint32_t nbOut = static_cast<uint32_t>(dnb + (1 << 15)) >> 16;
    uint32_t value = (nbOut << 16) - static_cast<uint32_t>(dnb);
    cs[k] = t.stateTable[(value >> nbOut) + t.deltaFindState[sym]];
  };
  auto encodeSym = [&](int k, uint8_t sym) {
    const FseTable& t = *newTables[k];
    if (t.rle) return;
    uint32_t nbOut = (cs[k] + static_cast<uint32_t>(t.deltaNbBits[sym])) >> 16;
    w.add(cs[k], static_cast<int>(nbOut));
    cs[k] = t.stateTable[(cs[k] >> nbOut) + t.deltaFindState[sym]];
  };
  auto flushC = [&](int k) {
    const FseTable& t = *newTables[k];
    if (!t.rle) w.add(cs[k], t.al);
  };
  auto extras = [&](const Sequence& q) {
    w.add(q.ll - llCodes[q.llCode].base, llCodes[q.llCode].bits);
    w.add(q.mlBase - mlCodes[q.mlCode].base, mlCodes[q.mlCode].bits);
    w.add(q.offBase - (1u << q.ofCode), q.ofCode);
  };
  uint32_t firstToEncode;
  if (convergedAt < nbSeq) {
    // Copy the bits of the unchanged sequences, and continue from their states.
    w.appendBytes(reinterpret_cast<const char*>(stream), convergedPos >> 3);
    int partial = static_cast<int>(convergedPos & 7);
    if (partial) {
      w.acc = stream[convergedPos >> 3] & ((1u << partial) - 1);
      w.nb = partial;
    }
    for (int k = 0; k < 3; ++k) {
      if (!newTables[k]->rle)
        cs[k] = (1u << newTables[k]->al) + convergedState[k];
    }
    firstToEncode = convergedAt;
  } else {
    const Sequence& last = seqs[nbSeq - 1];
    initC(2, last.mlCode);
    initC(1, last.ofCode);
    initC(0, last.llCode);
    extras(last);
    firstToEncode = nbSeq - 1;
  }
  stats.encoded += firstToEncode;
  stats.fullBlocks += convergedAt == nbSeq;
  for (uint32_t i = firstToEncode; i-- > 0;) {
    const Sequence& q = seqs[i];
    encodeSym(1, q.ofCode);
    encodeSym(2, q.mlCode);
    encodeSym(0, q.llCode);
    extras(q);
  }
  flushC(2);
  flushC(1);
  flushC(0);
  std::string bits = w.close();
  std::string& result = out;
  result.append(reinterpret_cast<const char*>(b), litSize + nbSeqBytes);
  result.push_back(static_cast<char>((newModes[0] << 6) | (newModes[1] << 4) |
                                     (newModes[2] << 2)));
  for (int k = 0; k < 3; ++k) {
    if (!newDescriptions[k].empty()) {
      result += newDescriptions[k];
    } else if (newModes[k] == modes[k]) {
      result.append(reinterpret_cast<const char*>(s + descBegin[k]),
                    descSize[k]);
    }
  }
  result += bits;
  ++stats.blocksRewritten;
  return Rewritten::rewritten;
}

// Make the blocks (block headers and contents, as in a frame) entry
// independent. Return the bytes that replace the first `restBegin` bytes of
// the blocks (the rest stays as it is), or nullopt if that is not possible.
struct Rewrite {
  std::string prefix;
  size_t restBegin = 0;
};
std::optional<Rewrite> entryIndependentPrefix(const char* data, size_t size,
                                              Stats& stats,
                                              size_t maxBlockSize = 1 << 17) {
  UnitState st;
  Rewrite out;
  size_t p = 0;
  while (p < size && !st.done()) {
    if (size - p < 3) return std::nullopt;
    const auto* h = reinterpret_cast<const uint8_t*>(data + p);
    uint32_t header = h[0] | (h[1] << 8) | (static_cast<uint32_t>(h[2]) << 16);
    bool isLast = header & 1;
    int type = (header >> 1) & 3;
    uint32_t bsize = header >> 3;
    size_t contentSize = type == 1 ? 1 : bsize;
    if (type == 3 || size - p - 3 < contentSize) return std::nullopt;
    if (type != 2) {
      out.prefix.append(data + p, 3 + contentSize);
    } else {
      size_t headerAt = out.prefix.size();
      out.prefix.append(3, '\0');
      auto r = rewriteBlock(h + 3, contentSize, st, stats, out.prefix);
      if (r == Rewritten::failure ||
          out.prefix.size() - headerAt - 3 > maxBlockSize) {
        ++stats.failures;
        return std::nullopt;
      }
      if (r == Rewritten::unchanged) {
        out.prefix.resize(headerAt);
        if (out.prefix.empty() && st.done()) {
          // The common case: the rest of the unit stays as it is.
          out.restBegin = p;
          return out;
        }
        out.prefix.append(data + p, 3 + contentSize);
      } else {
        uint32_t nh =
            (isLast ? 1u : 0u) | (2u << 1) |
            (static_cast<uint32_t>(out.prefix.size() - headerAt - 3) << 3);
        out.prefix[headerAt] = static_cast<char>(nh & 0xFF);
        out.prefix[headerAt + 1] = static_cast<char>((nh >> 8) & 0xFF);
        out.prefix[headerAt + 2] = static_cast<char>((nh >> 16) & 0xFF);
      }
    }
    p += 3 + contentSize;
    if (isLast) break;
  }
  if (out.prefix.empty()) {
    out.restBegin = 0;
  } else {
    out.restBegin = p;
  }
  return out;
}

}  // namespace

// _____________________________________________________________________________
Expected<std::vector<char>> makeEntryIndependent(ConstBytes blocks) {
  Stats stats;
  auto rewrite = entryIndependentPrefix(blocks.data(), blocks.size(), stats);
  if (!rewrite.has_value()) {
    return Error{"The blocks cannot be made entry independent",
                 ErrorCode::InvalidFormat};
  }
  std::vector<char> result(rewrite->prefix.begin(), rewrite->prefix.end());
  result.insert(
      result.end(),
      blocks.begin() + static_cast<std::ptrdiff_t>(rewrite->restBegin),
      blocks.end());
  return result;
}

// _____________________________________________________________________________
Expected<CompressedUnit> compressEntryIndependentUnit(ConstBytes data,
                                                      int compressionLevel) {
  // A context per thread: `ZSTD_compressCCtx` gives the same result as
  // `ZSTD_compress`, without allocating the context for every unit.
  thread_local std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context{
      ZSTD_createCCtx(), &ZSTD_freeCCtx};
  if (context == nullptr) {
    return Error{"Could not create a ZSTD compression context",
                 ErrorCode::ZstdFailure};
  }
  UninitializedBuffer frame(ZSTD_compressBound(data.size()));
  const size_t frameSize =
      ZSTD_compressCCtx(context.get(), frame.data(), frame.size(), data.data(),
                        data.size(), compressionLevel);
  if (ZSTD_isError(frameSize)) {
    return Error{
        std::string{"ZSTD compression failed: "} + ZSTD_getErrorName(frameSize),
        ErrorCode::ZstdFailure};
  }
  frame.resize(frameSize);
  auto frameBlocks = blocksOfFrame(frame);
  if (!frameBlocks.hasValue()) {
    return std::move(frameBlocks).error();
  }
  ConstBytes blocks = frameBlocks.value().blocks_;
  Stats stats;
  auto rewrite = entryIndependentPrefix(blocks.data(), blocks.size(), stats);
  CompressedUnit result;
  result.endsInStartState_ = true;
  if (!rewrite.has_value()) {
    // Raw blocks never depend on the state of the decoder.
    appendRawBlocks(result.blocks_, data);
    if (data.empty()) {
      BlockHeader emptyBlock{false, BlockHeader::Type::Raw, 0};
      (void)emptyBlock.append(result.blocks_);
    }
    return result;
  }
  result.blocks_.reserve(rewrite->prefix.size() + blocks.size() -
                         rewrite->restBegin);
  result.blocks_.insert(result.blocks_.end(), rewrite->prefix.begin(),
                        rewrite->prefix.end());
  result.blocks_.insert(
      result.blocks_.end(),
      blocks.begin() + static_cast<std::ptrdiff_t>(rewrite->restBegin),
      blocks.end());
  return result;
}

}  // namespace sectioned_zstd

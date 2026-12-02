// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Persistent overlay over a seeded sparse disk. The seed (the packed RAM disk the loader provides) stays the immutable base; the
// pages a running system changes are stored in a window of 4096-byte blocks on some other medium and put back on the next boot.
//
// Version 2 is double-buffered for power-loss safety:
//
//   block 0                    header: "SHNGDATA", version 2, header bytes 64, page count, SHA-256 of the seed, epoch, crc32
//   blocks 1 .. R              commit records, two 16-byte records per page (magic, sequence, epoch, slot, crc32)
//   blocks R+1 .. R+2*pages    two 4096-byte page slots per page
//
// A page write goes to the slot not named by the page's current record, then the new record is written to the record slot that
// does not hold the current record. A torn page write therefore leaves the old record valid, and a torn record block can only
// invalidate records whose other copy is in a different block; every page has at least one intact record and rolls back at most
// one generation. A page with no valid record is absent from the overlay. Discard bumps the header epoch; records from older
// epochs are ignored.
//
// Blocks are relative to the window and all integers are little endian. Ops: bool read(uint64_t block, uint32_t count, void *dst);
// bool write(uint64_t block, uint32_t count, const void *src); bool sync().
#include <stdint.h>
#include <string.h>

namespace persist {
constexpr uint32_t kBlock = 4096;
constexpr uint32_t kHeaderBytes = 64;
constexpr uint32_t kRecordBytes = 16;
constexpr uint32_t kRecordsPerBlock = kBlock / kRecordBytes;
constexpr uint8_t kRecordMagic0 = 0x53;
constexpr uint8_t kRecordMagic1 = 0x32;

inline uint32_t crc32 (const uint8_t *data, size_t bytes)
{
  uint32_t crc = 0xffffffffU;
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= data[i];
    for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
  }
  return ~crc;
}
inline void put32 (uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t (v >> (8 * i)); }
inline void put64 (uint8_t *p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t (v >> (8 * i)); }
inline uint32_t get32 (const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; --i) v = (v << 8) | p[i]; return v; }
inline uint64_t get64 (const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v; }

// The two records for a page live in different halves of the record area, so a
// torn record block can invalidate at most one copy of any page.
inline uint64_t recordAreaBlocks (uint64_t pages) { return (pages * kRecordBytes + kBlock - 1) / kBlock; }
inline uint64_t recordBlocks (uint64_t pages) { return 2 * recordAreaBlocks (pages); }
inline uint64_t recordIndex (uint64_t pages, uint64_t index, uint32_t copy)
{
  return (uint64_t) (copy & 1U) * recordAreaBlocks (pages) * kRecordsPerBlock + index;
}
inline uint64_t windowBlocks (uint64_t pages) { return 1 + recordBlocks (pages) + 2 * pages; }
inline uint64_t pageBlock (uint64_t pages, uint64_t index, uint32_t slot)
{
  return 1 + recordBlocks (pages) + 2 * index + (slot & 1U);
}

inline void encodeHeader (uint8_t block[kBlock], uint64_t pages, const uint8_t seed[32], uint32_t epoch)
{
  memset (block, 0, kBlock);
  memcpy (block, "SHNGDATA", 8);
  put32 (block + 8, 2);
  put32 (block + 12, kHeaderBytes);
  put64 (block + 16, pages);
  memcpy (block + 24, seed, 32);
  put32 (block + 56, epoch);
  put32 (block + 60, crc32 (block, 60));
}

// 0 valid and for this seed; 1 blank or foreign (no magic); 2 damaged (CRC, version, size); 3 valid but for another seed/size.
inline int checkHeader (const uint8_t block[kBlock], uint64_t pages, const uint8_t seed[32], uint32_t *epoch)
{
  if (memcmp (block, "SHNGDATA", 8)) return 1;
  if (get32 (block + 8) != 2 || get32 (block + 12) != kHeaderBytes || get32 (block + 60) != crc32 (block, 60)) return 2;
  if (epoch) *epoch = get32 (block + 56);
  if (get64 (block + 16) != pages || memcmp (block + 24, seed, 32)) return 3;
  return 0;
}

inline bool recordValid (const uint8_t *r, uint32_t epoch, uint32_t *sequence, uint32_t *slot)
{
  if (r[0] != kRecordMagic0 || r[1] != kRecordMagic1) return false;
  if (get32 (r + 12) != crc32 (r, 12)) return false;
  if (get32 (r + 6) != epoch) return false;
  if (sequence) *sequence = get32 (r + 2);
  if (slot) *slot = r[10] & 1U;
  return true;
}

inline void encodeRecord (uint8_t *r, uint32_t sequence, uint32_t epoch, uint32_t slot)
{
  memset (r, 0, kRecordBytes);
  r[0] = kRecordMagic0;
  r[1] = kRecordMagic1;
  put32 (r + 2, sequence);
  put32 (r + 6, epoch);
  r[10] = uint8_t (slot & 1U);
  r[11] = 1;
  put32 (r + 12, crc32 (r, 12));
}

enum class Open { Resumed, Fresh, Blank, Failed };

// Whether a requested persistence mode may publish the Data volume. Mode 0 is off. A nonzero mode that
// could not open its store, restores only part of its window, or finds no header when it needs one must
// leave Data unpublished: a refused attach must never look like a volatile but usable disk.
struct AttachFacts {
  unsigned mode;
  bool hasSeed, hasDriver, storeOpened, restored;
  Open overlay;
};
inline bool attachPublishes (const AttachFacts &f)
{
  if (!f.mode) return true;
  if (!f.hasSeed || !f.hasDriver || !f.storeOpened || !f.restored) return false;
  if (f.overlay == Open::Blank) return f.mode == 1;
  return f.overlay == Open::Fresh || f.overlay == Open::Resumed;
}

struct Overlay {
  uint64_t pages = 0, generation = 0, present = 0, repaired = 0;
  uint8_t *records = nullptr;      // recordBlocks(pages) * kBlock bytes, owned by the caller
  bool readOnly = true, active = false;
  int header = -1;                 // checkHeader result at open

  // The current valid record for page `index`, its sequence, slot and record index.
  bool find (uint64_t index, uint32_t *sequence, uint32_t *slot, uint64_t *which) const
  {
    if (!records || index >= pages) return false;
    bool found = false;
    uint32_t best = 0, bestSlot = 0;
    uint64_t bestWhich = 0;
    for (uint32_t copy = 0; copy < 2; ++copy) {
      uint64_t ri = recordIndex (pages, index, copy);
      uint32_t seq = 0, sl = 0;
      if (recordValid (records + ri * kRecordBytes, uint32_t (generation), &seq, &sl)) {
        if (!found || seq > best) { best = seq; bestSlot = sl; bestWhich = ri; found = true; }
      }
    }
    if (found) {
      if (sequence) *sequence = best;
      if (slot) *slot = bestSlot;
      if (which) *which = bestWhich;
    }
    return found;
  }

  bool has (uint64_t i) const { return find (i, nullptr, nullptr, nullptr); }

  // `readOnly`: never write; a stale or blank window is reported (Blank) and left alone. Otherwise it is initialised: the record
  // area is zeroed first and the header last, so a tear leaves no valid header.
  template <class Ops> Open open (Ops &ops, uint64_t pageCount, const uint8_t seed[32], bool ro, uint8_t *recordBuffer, bool discard = false)
  {
    pages = pageCount; records = recordBuffer; readOnly = ro; present = 0; active = false; generation = 0; repaired = 0;
    uint8_t *block = records;  // one record block of scratch; reloaded below
    uint32_t epoch = 0;
    if (!pages || !records || !ops.read (0, 1, block)) return Open::Failed;
    header = checkHeader (block, pages, seed, &epoch);
    generation = epoch;
    if (header == 0 && discard && !ro) header = 3;
    if (header == 0) {
      /* Read the record area in 8-block (32 KiB) runs. One CMD18 per run
       * replaces eight one-block reads, which is what made the 6 GiB open
       * cost about 18 s of controller time. */
      constexpr uint32_t kOpenBatch = 8;
      uint64_t blocksTotal = recordBlocks (pages);
      for (uint64_t b = 0; b < blocksTotal; b += kOpenBatch) {
        uint32_t n = (blocksTotal - b < kOpenBatch) ?
            uint32_t (blocksTotal - b) : kOpenBatch;
        if (!ops.read (1 + b, n, records + b * kBlock)) return Open::Failed;
      }
      for (uint64_t i = 0; i < pages; ++i) if (has (i)) ++present;
      // A page whose second record write was refused keeps one valid copy. Its
      // record block can later be torn by another page's write, which would
      // erase the only copy, so restore the missing copy before serving reads.
      if (!readOnly) {
        for (uint64_t i = 0; i < pages; ++i) {
          uint64_t ri0 = recordIndex (pages, i, 0), ri1 = recordIndex (pages, i, 1);
          bool v0 = recordValid (records + ri0 * kRecordBytes, uint32_t (generation), nullptr, nullptr);
          bool v1 = recordValid (records + ri1 * kRecordBytes, uint32_t (generation), nullptr, nullptr);
          if (v0 == v1) continue;
          uint64_t good = v0 ? ri0 : ri1, missing = v0 ? ri1 : ri0;
          memcpy (records + missing * kRecordBytes, records + good * kRecordBytes, kRecordBytes);
          uint64_t rb = (missing * kRecordBytes) / kBlock;
          if (!ops.write (1 + rb, 1, records + rb * kBlock)) return Open::Failed;
          ++repaired;
        }
        if (repaired && !ops.sync ()) return Open::Failed;
      }
      active = true;
      return Open::Resumed;
    }
    if (ro) return Open::Blank;
    // Clear any old record blocks. A blank window reads as zeros and needs
    // no writes; a damaged/foreign header is refused by the board policy
    // before this point.
    static const uint8_t zero[kBlock] = {};
    for (uint64_t b = 0; b < recordBlocks (pages); ++b) {
      uint8_t *slot = records + b * kBlock;
      if (!ops.read (1 + b, 1, slot)) return Open::Failed;
      if (memcmp (slot, zero, kBlock)) {
        memset (slot, 0, kBlock);
        if (!ops.write (1 + b, 1, slot)) return Open::Failed;
      }
    }
    if (!ops.sync ()) return Open::Failed;
    generation = (header == 3 || header == 2) ? generation + 1 : 1;
    encodeHeader (block, pages, seed, uint32_t (generation));
    if (!ops.write (0, 1, block) || !ops.sync ()) return Open::Failed;
    active = true;
    return Open::Fresh;
  }

  // Reads `count` consecutive present pages into `data` (count * kBlock bytes). Returns false if any page is absent or the
  // medium refuses; a caller that checked has() for the whole range can use this instead of raw pageBlock arithmetic.
  template <class Ops> bool readRun (Ops &ops, uint64_t index, uint32_t count, void *data)
  {
    if (!active || !count || index >= pages || count > pages - index) return false;
    uint8_t *bytes = static_cast<uint8_t *> (data);
    for (uint64_t i = index; i < index + count;) {
      uint32_t slot = 0;
      if (!find (i, nullptr, &slot, nullptr)) return false;
      uint64_t first = pageBlock (pages, i, slot);
      uint32_t n = 1;
      /* Merge adjacent selected slots (page i slot 1 and page i+1 slot 0
       * are consecutive blocks) so one store read serves the run. */
      while (i + n < index + count) {
        uint32_t next = 0;
        if (!find (i + n, nullptr, &next, nullptr)) return false;
        if (pageBlock (pages, i + n, next) != first + n) break;
        ++n;
      }
      if (!ops.read (first, n, bytes + (i - index) * kBlock)) return false;
      i += n;
    }
    return true;
  }

  // Calls load(index, page) for every present page, in order, reading the page's selected slot. `scratch` must hold one page.
  template <class Ops, class Load> bool forEachPresent (Ops &ops, Load &load, uint8_t *scratch, uint32_t maxRun)
  {
    if (!maxRun || !scratch) return false;
    for (uint64_t i = 0; i < pages; ++i) {
      uint32_t slot = 0;
      if (!find (i, nullptr, &slot, nullptr)) continue;
      if (!ops.read (pageBlock (pages, i, slot), 1, scratch)) return false;
      if (!load (i, scratch)) return false;
    }
    return true;
  }

  // Writes `count` consecutive pages starting at `index` (count * kBlock bytes at data). Each page goes to the alternate slot,
  // then its record is committed. On false the run may be partly on the medium, but no record names a torn page; the caller must
  // stop using the overlay.
  template <class Ops> bool writeRun (Ops &ops, uint64_t index, uint32_t count, const void *data)
  {
    if (readOnly || !active || !count || index >= pages || count > pages - index) return false;
    const uint8_t *bytes = static_cast<const uint8_t *>(data);
    for (uint64_t i = index; i < index + count; ++i) {
      uint32_t sequence = 0, slot = 0;
      uint64_t which = 0;
      bool had = find (i, &sequence, &slot, &which);
      uint32_t newSlot = had ? (slot ^ 1U) : 0U;
      uint32_t newSequence = had ? sequence + 1U : 1U;
      if (!ops.write (pageBlock (pages, i, newSlot), 1, bytes + (i - index) * kBlock)) return false;
      uint64_t areaRecords = recordAreaBlocks (pages) * kRecordsPerBlock;
      uint32_t otherCopy = (had && which >= areaRecords) ? 0U : 1U;
      // A new page gets both record copies, so a later torn block can only
      // invalidate one of them. An existing page keeps its current copy and
      // updates the other.
      uint32_t firstCopy = had ? otherCopy : 0U;
      uint32_t copies = had ? 1U : 2U;
      for (uint32_t c = 0; c < copies; ++c) {
        uint64_t ri = recordIndex (pages, i, firstCopy + c);
        uint64_t rb = (ri * kRecordBytes) / kBlock;
        uint32_t off = uint32_t ((ri * kRecordBytes) % kBlock);
        uint8_t *recordBlock = records + rb * kBlock;
        /* `records` is the media image read at open and updated on every
         * successful record write. Re-reading the 4 KiB block here cost eight
         * single-sector CMD17s per commit (each with its 40 us settle) and
         * could only refresh bytes this single writer already owns. */
        uint8_t oldRecord[kRecordBytes];
        uint32_t sector = off / 512U;
        uint8_t *recordSector = recordBlock + sector * 512U;
        uint8_t oldSector[512];
        memcpy (oldRecord, recordBlock + off, kRecordBytes);
        memcpy (oldSector, recordSector, sizeof (oldSector));
        encodeRecord (recordBlock + off, newSequence, uint32_t (generation), newSlot);
        // Only the 512-byte sector holding this record changes. Writing the
        // whole 4 KiB block cost eight CMD24 for every record copy; the
        // sector write costs one and leaves the other 255 records untouched.
        if (!ops.writeSector (1 + rb, sector, recordSector)) {
          // The in-memory record must not advance past the medium: a later
          // read in this open would otherwise serve a page whose commit the
          // medium never accepted. Restore the whole sector in case the
          // controller wrote part of it.
          memcpy (recordSector, oldSector, sizeof (oldSector));
          memcpy (recordBlock + off, oldRecord, kRecordBytes);
          return false;
        }
      }
      if (!had) ++present;
    }
    return true;
  }
  template <class Ops> bool writePage (Ops &ops, uint64_t index, const void *page) { return writeRun (ops, index, 1, page); }
};
}  // namespace persist

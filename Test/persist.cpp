// Host test for the v2 double-buffered persistent overlay: header, two page
// slots, two commit records per page, torn page and torn record writes.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>
#include "../PersistOverlay.h"
using namespace persist;

struct Medium {
  std::vector<uint8_t> data;
  uint32_t sectorsLeft = ~0u;
  uint32_t tearSectorOnce = 0;      // report success after writing half a sector
  unsigned writes = 0, syncs = 0, reads = 0;
  bool failSync = false;
  explicit Medium(uint64_t blocks) : data(blocks * kBlock, 0xA5) {}
  bool read(uint64_t b, uint32_t n, void *d) {
    ++reads;
    memcpy(d, &data[b * kBlock], (size_t) n * kBlock);
    return true;
  }
  bool write(uint64_t b, uint32_t n, const void *s) {
    ++writes;
    const uint8_t *p = (const uint8_t *) s;
    for (size_t done = 0; done < (size_t) n * kBlock; done += 512) {
      if (!sectorsLeft) return false;
      memcpy(&data[b * kBlock + done], p + done, 512);
      --sectorsLeft;
    }
    return true;
  }
  bool sync() { ++syncs; return !failSync; }
  bool writeSector(uint64_t b, uint32_t s, const void *p) {
    ++writes;
    if (!sectorsLeft) return false;
    if (tearSectorOnce) {
      --tearSectorOnce;
      memcpy(&data[b * kBlock + (size_t) s * 512], p, 256);
      return true;
    }
    memcpy(&data[b * kBlock + (size_t) s * 512], p, 512);
    --sectorsLeft;
    return true;
  }
};

static std::vector<uint8_t> pageOf(uint8_t v) { return std::vector<uint8_t>(kBlock, v); }
static bool allOf(const uint8_t *p, uint8_t v) {
  for (uint32_t i = 0; i < kBlock; ++i) if (p[i] != v) return false;
  return true;
}
struct One {
  uint64_t want; uint8_t *out; bool found = false;
  bool operator()(uint64_t i, const uint8_t *p) {
    if (i == want) { memcpy(out, p, kBlock); found = true; }
    return true;
  }
};
static bool loadPage(Overlay &o, Medium &m, uint64_t i, uint8_t *out) {
  uint8_t scratch[kBlock];
  One one{i, out};
  return o.forEachPresent(m, one, scratch, 1) && one.found;
}

int main() {
  const uint64_t pages = 4097;
  uint8_t seedA[32], seedB[32];
  memset(seedA, 1, 32); memset(seedB, 2, 32);
  assert(recordAreaBlocks(pages) == 17 && recordBlocks(pages) == 34);
  assert(windowBlocks(pages) == 1 + 34 + 2 * pages);
  Medium m(windowBlocks(pages));
  std::vector<uint8_t> bits(recordBlocks(pages) * kBlock);

  // Blank read-only open writes nothing; read-write initialises.
  { Overlay o; assert(o.open(m, pages, seedA, true, bits.data()) == Open::Blank && m.writes == 0 && !o.active && o.header == 1); }
  Overlay o;
  assert(o.open(m, pages, seedA, false, bits.data()) == Open::Fresh && o.active && o.present == 0 && o.generation == 1);
  assert(o.writePage(m, 0, pageOf(0x11).data()));
  assert(o.writePage(m, 4000, pageOf(0x22).data()));
  assert(o.writePage(m, pages - 1, pageOf(0x33).data()));
  assert(!o.writePage(m, pages, pageOf(0).data()));
  std::vector<uint8_t> run(8 * kBlock);
  for (int i = 0; i < 8; ++i) memset(&run[i * kBlock], 0x70 + i, kBlock);
  assert(o.writeRun(m, 100, 8, run.data()) && o.present == 11);
  assert(!o.writeRun(m, pages - 2, 3, run.data()));

  // Reopen and read every present page.
  { Overlay r; std::vector<uint8_t> b2(bits.size());
    assert(r.open(m, pages, seedA, true, b2.data()) == Open::Resumed && r.present == 11);
    assert(r.has(0) && r.has(4000) && r.has(pages - 1) && r.has(107) && !r.has(1) && !r.has(108));
    uint8_t out[kBlock];
    assert(loadPage(r, m, 0, out) && allOf(out, 0x11));
    assert(loadPage(r, m, 4000, out) && allOf(out, 0x22));
    assert(loadPage(r, m, pages - 1, out) && allOf(out, 0x33));
    assert(loadPage(r, m, 107, out) && allOf(out, 0x77));
    assert(!r.writePage(m, 1, pageOf(9).data()));
  }
  // Overwriting a present page keeps it present.
  { unsigned before = m.writes; assert(o.writePage(m, 0, pageOf(0x12).data()) && m.writes > before && o.present == 11); }

  // A single valid record is repaired before a read-write open serves reads.
  { Medium t = m; uint64_t ri = recordIndex(pages, 0, 1);
    uint64_t rb = 1 + (ri * kRecordBytes) / kBlock;
    memset(&t.data[rb * kBlock + (ri * kRecordBytes) % kBlock], 0, kRecordBytes);
    Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Resumed && w.repaired == 1 && w.has(0));
    Overlay r; std::vector<uint8_t> b3(bits.size());
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed && r.present == 11); }

  // A read-only open leaves the missing copy alone.
  { Medium t = m; uint64_t ri = recordIndex(pages, 0, 1);
    uint64_t rb = 1 + (ri * kRecordBytes) / kBlock;
    memset(&t.data[rb * kBlock + (ri * kRecordBytes) % kBlock], 0, kRecordBytes);
    unsigned before = t.writes; Overlay r; std::vector<uint8_t> b2(bits.size());
    assert(r.open(t, pages, seedA, true, b2.data()) == Open::Resumed && r.repaired == 0 && t.writes == before); }
  // Another seed is stale; read-write open starts a new epoch.
  { Medium copy = m; Overlay r; std::vector<uint8_t> b2(bits.size());
    assert(r.open(copy, pages, seedB, true, b2.data()) == Open::Blank && r.header == 3 && r.present == 0);
    assert(r.open(copy, pages, seedB, false, b2.data()) == Open::Fresh && r.generation == 2 && r.present == 0); }
  // Explicit reset discards a valid overlay.
  { Medium copy = m; Overlay r; std::vector<uint8_t> b2(bits.size());
    assert(r.open(copy, pages, seedA, false, b2.data(), true) == Open::Fresh && r.present == 0 && r.generation == 2);
    Overlay q; std::vector<uint8_t> b3(bits.size());
    assert(q.open(copy, pages, seedA, true, b3.data()) == Open::Resumed && q.present == 0); }

  // A new page whose first record write fails is not present.
  { Medium t = m; Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Resumed);
    t.sectorsLeft = 8;                 // page write succeeds, first record does not
    assert(!w.writePage(t, 6, pageOf(0x55).data()));
    t.sectorsLeft = ~0u;
    Overlay r; std::vector<uint8_t> b3(bits.size());
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed && !r.has(6)); }

  // An overwrite whose record write fails keeps the old page.
  { Medium t = m; Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Resumed);
    t.sectorsLeft = 8;
    assert(!w.writePage(t, 0, pageOf(0x66).data()));
    t.sectorsLeft = ~0u;
    Overlay r; std::vector<uint8_t> b3(bits.size());
    uint8_t out[kBlock];
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed &&
        r.has(0) && loadPage(r, t, 0, out) && allOf(out, 0x12)); }

  // The failed overwrite must also leave the live open on the old record: an
  // in-memory record that advanced before the medium accepted it would serve
  // a page no later boot can find.
  { Medium t = m; Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Resumed);
    t.sectorsLeft = 8;
    assert(!w.writePage(t, 0, pageOf(0x67).data()));
    t.sectorsLeft = ~0u;
    uint8_t out[kBlock];
    assert(w.has(0) && loadPage(w, t, 0, out) && allOf(out, 0x12)); }

  // A new page whose second record write fails is still readable from the one
  // copy the medium accepted; the run reports failure and does not count it.
  { Medium t = m; Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Resumed);
    t.sectorsLeft = 9;                 // page and first record fit, second does not
    assert(!w.writePage(t, 200, pageOf(0x68).data()));
    t.sectorsLeft = ~0u;
    uint8_t out[kBlock];
    assert(w.has(200) && loadPage(w, t, 200, out) && allOf(out, 0x68));
    assert(w.present == 11);
    Overlay r; std::vector<uint8_t> b3(bits.size());
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed && r.has(200) && r.present == 12); }

  // Damaged header is reported; read-write open replaces it.
  { Medium t = m; t.data[20] ^= 1; Overlay r; std::vector<uint8_t> b2(bits.size());
    assert(r.open(t, pages, seedA, true, b2.data()) == Open::Blank && r.header == 2);
    assert(r.open(t, pages, seedA, false, b2.data()) == Open::Fresh && r.present == 0); }

  // Failed initialization leaves no valid header.
  { Medium t(windowBlocks(pages)); t.failSync = true; Overlay r; std::vector<uint8_t> b2(bits.size());
    assert(r.open(t, pages, seedA, false, b2.data()) == Open::Failed);
    t.failSync = false; Overlay q; assert(q.open(t, pages, seedA, true, b2.data()) == Open::Blank && q.header == 1); }

  // Torn page overwrite: the old record still names the old slot.
  { Medium t(windowBlocks(pages)); Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Fresh && w.writePage(t, 0, pageOf(0xaa).data()));
    t.sectorsLeft = 4;
    assert(!w.writePage(t, 0, pageOf(0xbb).data()));
    t.sectorsLeft = ~0u;
    Overlay r; std::vector<uint8_t> b3(bits.size()); uint8_t out[kBlock];
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed && r.has(0) &&
        loadPage(r, t, 0, out) && allOf(out, 0xaa)); }

  // Torn 512-byte record sector: the commit reports success but only half
  // of the new record is durable. Its CRC fails, so the old copy wins.
  { Medium t(windowBlocks(pages)); Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Fresh && w.writePage(t, 0, pageOf(0xaa).data()));
    t.tearSectorOnce = 1;
    assert(w.writePage(t, 0, pageOf(0xbb).data()));
    t.tearSectorOnce = 0; t.sectorsLeft = ~0u;
    Overlay r; std::vector<uint8_t> b3(bits.size()); uint8_t out[kBlock];
    // If the tear left the new record valid it names the fully written
    // slot; otherwise its CRC fails and the old copy wins. Either page is
    // whole; a mixed page is the failure this case looks for.
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed && r.has(0) &&
        loadPage(r, t, 0, out) && (allOf(out, 0xaa) || allOf(out, 0xbb))); }

  // Torn record block: old or new, never mixed.
  { Medium t(windowBlocks(pages)); Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Fresh && w.writePage(t, 0, pageOf(0xaa).data()));
    t.sectorsLeft = 8;                 // page lands, the record sector fails
    w.writePage(t, 0, pageOf(0xbb).data());
    t.sectorsLeft = ~0u;
    Overlay r; std::vector<uint8_t> b3(bits.size()); uint8_t out[kBlock];
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed && r.has(0) &&
        loadPage(r, t, 0, out) && (allOf(out, 0xaa) || allOf(out, 0xbb))); }

  // A torn record block does not lose an unrelated page: its other copy is
  // in the other half of the record area.
  { Medium t(windowBlocks(pages)); Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Fresh);
    assert(w.writePage(t, 0, pageOf(0xaa).data()) && w.writePage(t, 1, pageOf(0xcc).data()));
    t.sectorsLeft = 8;
    w.writePage(t, 0, pageOf(0xbb).data());
    t.sectorsLeft = ~0u;
    Overlay r; std::vector<uint8_t> b3(bits.size()); uint8_t out[kBlock];
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed);
    assert(loadPage(r, t, 1, out) && allOf(out, 0xcc));
    assert(r.has(0) && loadPage(r, t, 0, out) && (allOf(out, 0xaa) || allOf(out, 0xbb))); }

  // A torn new page is absent: no record names it.
  { Medium t(windowBlocks(pages)); Overlay w; std::vector<uint8_t> b2(bits.size());
    assert(w.open(t, pages, seedA, false, b2.data()) == Open::Fresh);
    t.sectorsLeft = 4;
    assert(!w.writePage(t, 2, pageOf(0xdd).data()));
    t.sectorsLeft = ~0u;
    Overlay r; std::vector<uint8_t> b3(bits.size()); uint8_t out[kBlock];
    assert(r.open(t, pages, seedA, true, b3.data()) == Open::Resumed && !r.has(2) && !loadPage(r, t, 2, out)); }

  // Sector-boundary crash model: cut the medium after every 512-byte sector
  // write of an overwrite, a first-ever page and a three-page run. Reopening
  // must leave every touched page wholly old or wholly new; a first-ever page
  // may instead be absent (no record names it).
  {
    Medium base(windowBlocks(pages)); Overlay w; std::vector<uint8_t> b0(bits.size());
    assert(w.open(base, pages, seedA, false, b0.data()) == Open::Fresh);
    assert(w.writePage(base, 0, pageOf(0xA0).data()));
    assert(w.writePage(base, 1, pageOf(0xB0).data()));

    auto cutLoop = [&](unsigned total,
        const std::function<void(Overlay &, Medium &)> &operation,
        const std::function<void(Overlay &, Medium &)> &verify) {
      for (unsigned cut = 0; cut <= total; ++cut) {
        Medium t = base;
        Overlay o; std::vector<uint8_t> b1(bits.size());
        assert(o.open(t, pages, seedA, false, b1.data()) == Open::Resumed);
        t.sectorsLeft = cut;
        operation(o, t);
        t.sectorsLeft = ~0u;
        Medium v = t;
        Overlay r; std::vector<uint8_t> b2(bits.size());
        assert(r.open(v, pages, seedA, true, b2.data()) == Open::Resumed);
        verify(r, v);
      }
    };

    // Overwrite: 8 slot sectors + 1 record sector.
    cutLoop(9,
        [&](Overlay &o, Medium &t) { (void) o.writePage(t, 0, pageOf(0xA1).data()); },
        [&](Overlay &r, Medium &t) {
          uint8_t out[kBlock];
          assert(r.present == 2 && r.has(0) && loadPage(r, t, 0, out) &&
              (allOf(out, 0xA0) || allOf(out, 0xA1)));
          assert(r.has(1) && loadPage(r, t, 1, out) && allOf(out, 0xB0));
        });

    // First-ever page: 8 slot sectors + 2 record sectors.
    cutLoop(10,
        [&](Overlay &o, Medium &t) { (void) o.writePage(t, 2, pageOf(0xC0).data()); },
        [&](Overlay &r, Medium &t) {
          uint8_t out[kBlock];
          assert(r.has(0) && loadPage(r, t, 0, out) && allOf(out, 0xA0));
          assert(r.has(1) && loadPage(r, t, 1, out) && allOf(out, 0xB0));
          assert(r.present == (r.has(2) ? 3u : 2u));
          if (r.has(2)) assert(loadPage(r, t, 2, out) && allOf(out, 0xC0));
        });

    // Three-page run: 24 slot sectors + 2 existing + 2 new-page records.
    std::vector<uint8_t> run(3 * kBlock);
    memset(&run[0], 0xA2, kBlock);
    memset(&run[kBlock], 0xB2, kBlock);
    memset(&run[2 * kBlock], 0xC2, kBlock);
    cutLoop(28,
        [&](Overlay &o, Medium &t) { (void) o.writeRun(t, 0, 3, run.data()); },
        [&](Overlay &r, Medium &t) {
          uint8_t out[kBlock];
          assert(r.has(0) && loadPage(r, t, 0, out) &&
              (allOf(out, 0xA0) || allOf(out, 0xA2)));
          assert(r.has(1) && loadPage(r, t, 1, out) &&
              (allOf(out, 0xB0) || allOf(out, 0xB2)));
          assert(r.present == (r.has(2) ? 3u : 2u));
          if (r.has(2)) assert(loadPage(r, t, 2, out) && allOf(out, 0xC2));
        });
  }

  puts("PASS: v2 overlay header, slots, records, torn writes, reset");
}

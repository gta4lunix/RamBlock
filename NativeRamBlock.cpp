// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IOBSD.h>
#include <sys/param.h>
#include <libkern/crypto/sha2.h>
#include <mach/machine.h>
#include <machine/machine_routines.h>
#include <vm/vm_kern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "SparseDisk.h"
#include "PersistOverlay.h"
#include "DirectDisk.h"

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
int native_ram_block_volume_device(const char *, dev_t *, char *, size_t);
volatile uint32_t native_ram_block_ready = 0;
volatile uint64_t native_ram_block_bytes = 0;
volatile uint64_t native_ram_block_reads = 0;
volatile uint64_t native_ram_block_writes = 0;
volatile uint64_t native_ram_block_failures = 0;
volatile uint64_t native_ram_block_resident_bytes = 0;
volatile uint32_t native_ram_block_sparse = 0;
volatile uint64_t native_ram_block_lock_wait_ns = 0;
volatile uint64_t native_ram_block_lock_hold_ns = 0;
volatile uint64_t native_ram_block_lock_hold_max_ns = 0;
volatile uint64_t native_ram_block_read_lock_wait_ns = 0;
volatile uint64_t native_ram_block_write_lock_wait_ns = 0;
volatile uint64_t native_ram_block_read_lock_max_ns = 0;
volatile uint64_t native_ram_block_write_lock_max_ns = 0;
volatile uint64_t native_ram_block_read_waits = 0;
volatile uint64_t native_ram_block_write_waits = 0;
volatile uint64_t native_ram_block_read_wait_1ms = 0;
volatile uint64_t native_ram_block_read_wait_10ms = 0;
volatile uint64_t native_ram_block_read_wait_100ms = 0;
volatile uint32_t native_ram_block_read_waiters = 0;
volatile uint64_t native_ram_block_read_lock_hold_max_ns = 0;
volatile uint64_t native_ram_block_write_lock_hold_max_ns = 0;
volatile uint64_t native_ram_block_gate_handoffs = 0;
volatile uint64_t native_ram_block_read_wait_handoffs_max = 0;
volatile uint64_t native_ram_block_writer_deferrals = 0;
volatile uint64_t native_ram_block_writer_deferral_timeouts = 0;
volatile uint64_t native_ram_block_read_bytes = 0;
volatile uint64_t native_ram_block_write_bytes = 0;
uint8_t native_ram_block_seed_sha256[32];
// Optional persistence of the changed pages through a board-provided store window (see PersistOverlay.h). All weak: a build
// without the provider keeps the volatile disk.
unsigned native_ufs_store_mode(void) __attribute__((weak_import));
int native_ufs_store_open(uint64_t, uint64_t *, const char **) __attribute__((weak_import));
int native_ufs_store_read(uint64_t, uint32_t, void *) __attribute__((weak_import));
int native_ufs_store_write(uint64_t, uint32_t, const void *) __attribute__((weak_import));
int native_ufs_store_write_sector(uint64_t, uint32_t, const void *) __attribute__((weak_import));
int native_ufs_store_sync(void) __attribute__((weak_import));
unsigned native_ufs_store_gpt_check(void) __attribute__((weak_import));
extern volatile uint32_t gta4l_store_cut_mode __attribute__((weak_import));
// Diagnostics. state: 0 off, 1 blank (read-only probe), 2 resumed, 3 fresh, 4 refused/failed, 5 degraded after an I/O error,
// 6 resumed read-only (probe). header: persist::checkHeader result.
volatile uint32_t native_data_persist_state = 0, native_data_persist_header = 9, native_data_persist_gpt = 0xff, native_data_persist_gpt_after = 0xff;
volatile uint64_t native_data_persist_pages = 0, native_data_persist_loaded = 0, native_data_persist_writes = 0,
                  native_data_persist_syncs = 0, native_data_persist_errors = 0, native_data_persist_first_lba = 0,
                  native_data_persist_present = 0, native_data_persist_repaired = 0;
}

// q1: separate the RamBlock lock wait of reads and writes. The histogram
// counts read lock acquisitions at or above each overlapping threshold.
static void
accountLockWait(bool write, uint64_t ns)
{
  volatile uint64_t *total = write ? &native_ram_block_write_lock_wait_ns :
      &native_ram_block_read_lock_wait_ns;
  volatile uint64_t *maximum = write ? &native_ram_block_write_lock_max_ns :
      &native_ram_block_read_lock_max_ns;
  uint64_t prior;

  __atomic_fetch_add(total, ns, __ATOMIC_RELAXED);
  prior = __atomic_load_n(maximum, __ATOMIC_RELAXED);
  while ((ns > prior) && !__atomic_compare_exchange_n(maximum, &prior, ns, 0,
      __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
  }
  if (write) {
    __atomic_fetch_add(&native_ram_block_write_waits, 1u, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&native_ram_block_read_waits, 1u, __ATOMIC_RELAXED);
    if (ns >= 100000000ull) {
      __atomic_fetch_add(&native_ram_block_read_wait_100ms, 1u,
          __ATOMIC_RELAXED);
    } else if (ns >= 10000000ull) {
      __atomic_fetch_add(&native_ram_block_read_wait_10ms, 1u,
          __ATOMIC_RELAXED);
    } else if (ns >= 1000000ull) {
      __atomic_fetch_add(&native_ram_block_read_wait_1ms, 1u,
          __ATOMIC_RELAXED);
    }
  }
}

// q3: how many lock handoffs elapsed while a reader was waiting. A read wait
// far above the longest single hold means the reader was passed over many
// times, not blocked by one long media operation.
static void
accountReadWaitHandoffs(uint64_t before)
{
  uint64_t after = __atomic_load_n(&native_ram_block_gate_handoffs,
      __ATOMIC_RELAXED);
  uint64_t delta = after - before;
  uint64_t prior = __atomic_load_n(
      &native_ram_block_read_wait_handoffs_max, __ATOMIC_RELAXED);

  while ((delta > prior) && !__atomic_compare_exchange_n(
      &native_ram_block_read_wait_handoffs_max, &prior, delta, 0,
      __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
  }
}

class NativeRamBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeRamBlock)
  IOLock *gate = nullptr;
  IOLock *admission = nullptr;
  uint32_t admissionEvent = 0;
  void accountReadAcquire(void) {
    if (__atomic_fetch_sub(&native_ram_block_read_waiters, 1u,
        __ATOMIC_RELAXED) == 1u) {
      IOLockLock(admission);
      IOLockWakeup(admission, &admissionEvent, false);
      IOLockUnlock(admission);
    }
  }
  void gateWriterWaitForReaders(void) {
    AbsoluteTime deadline;

    if (__atomic_load_n(&native_ram_block_read_waiters,
        __ATOMIC_RELAXED) == 0u) {
      return;
    }
    __atomic_fetch_add(&native_ram_block_writer_deferrals, 1u,
        __ATOMIC_RELAXED);
    IOLockLock(admission);
    if (__atomic_load_n(&native_ram_block_read_waiters,
        __ATOMIC_RELAXED) != 0u) {
      nanoseconds_to_absolutetime(50000000ull, &deadline);
      deadline += mach_absolute_time();
      while (__atomic_load_n(&native_ram_block_read_waiters,
          __ATOMIC_RELAXED) != 0u) {
        if (IOLockSleepDeadline(admission, &admissionEvent,
            deadline, THREAD_UNINT) != THREAD_AWAKENED) {
          break;
        }
      }
      if (__atomic_load_n(&native_ram_block_read_waiters,
          __ATOMIC_RELAXED) != 0u) {
        __atomic_fetch_add(&native_ram_block_writer_deferral_timeouts, 1u,
            __ATOMIC_RELAXED);
      }
    }
    IOLockUnlock(admission);
  }
  void accountUnlock(uint64_t locked, bool write) {
    uint64_t now = mach_absolute_time(), ns = 0;
    uint64_t prior;
    volatile uint64_t *holdMax = write ?
        &native_ram_block_write_lock_hold_max_ns :
        &native_ram_block_read_lock_hold_max_ns;
    absolutetime_to_nanoseconds(now - locked, &ns);
    __atomic_fetch_add(&native_ram_block_lock_hold_ns, ns, __ATOMIC_RELAXED);
    prior = __atomic_load_n(&native_ram_block_lock_hold_max_ns, __ATOMIC_RELAXED);
    while ((ns > prior) &&
        !__atomic_compare_exchange_n(&native_ram_block_lock_hold_max_ns,
        &prior, ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    prior = __atomic_load_n(holdMax, __ATOMIC_RELAXED);
    while ((ns > prior) && !__atomic_compare_exchange_n(holdMax, &prior, ns,
        0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    __atomic_fetch_add(&native_ram_block_gate_handoffs, 1u, __ATOMIC_RELAXED);
    IOLockUnlock(gate);
  }
  uint8_t *memory = nullptr;
  uint64_t capacity = 0;
  bool online = false;
  RamSparseDisk sparse = {};
  // A disk above 2 GiB keeps only the nonzero pages of its seed (SeedDisk.h), in memory proportional to the content, and is served by the
  // direct (store-backed) path alone: it needs the persistent store open read-write, or its requests fail.
  SeedDisk big = {};
  bool isBig = false;
  uint8_t seedHash[32] = {};
  persist::Overlay overlay;
  uint8_t *overlayBits = nullptr, *stage = nullptr;   // stage: kStagePages pages, one write or read run
  static constexpr uint32_t kStagePages = 32;
  bool storeAttached = false, storeRefused = false;
  // Direct mode (the store is open read-write): changed pages live in the store window only, never in RAM; reads of them go to the
  // window. A failed store write stops all further writes (a page the system was told is written must be on the medium).
  bool direct = false, directFailed = false;
  struct StoreOps {
    NativeRamBlock &self;
    uint32_t recordsSinceSlot = 0;   // mode-3 cut: records after the last page slot
    explicit StoreOps(NativeRamBlock *owner) : self(*owner) {}
    bool read(uint64_t b, uint32_t n, void *d) { __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED); return native_ufs_store_read(b, n, d); }
    bool write(uint64_t b, uint32_t n, const void *s) {
      uint64_t records = persist::recordBlocks(self.overlay.pages);
      if (b >= 1 + records) recordsSinceSlot = 0;   // a page slot starts a commit
      if (!native_ufs_store_write(b, n, s)) return false;
      if (&gta4l_store_cut_mode && gta4l_store_cut_mode) {
        bool page = b >= 1 + records, record = b >= 1 && b < 1 + records;
        if ((gta4l_store_cut_mode == 1 && page) ||
            (gta4l_store_cut_mode == 2 && record)) {
          panic("GTA4L-STORE-CUT mode=%u block=%llu", gta4l_store_cut_mode,
              (unsigned long long)b);
        }
      }
      return true;
    }
    bool sync() { return native_ufs_store_sync(); }
    // One 512-byte sector of a 4 KiB store block: the commit record lives in
    // a fixed sector, so the other seven need no write.
    bool writeSector(uint64_t b, uint32_t s, const void *d) {
      uint64_t records = persist::recordBlocks(self.overlay.pages);
      if ((&gta4l_store_cut_mode) && (gta4l_store_cut_mode == 3) &&
          (b >= 1) && (b < 1 + records)) {
        /* A new page writes copy 0 then copy 1; cut before copy 1 so the
         * audit sees exactly one durable record for a first-ever page. */
        recordsSinceSlot++;
        if (recordsSinceSlot == 2) {
          panic("GTA4L-STORE-CUT mode=3 block=%llu sector=%u",
              (unsigned long long)b, s);
        }
      }
      if (!native_ufs_store_write_sector(b, s, d)) return false;
      if (&gta4l_store_cut_mode && gta4l_store_cut_mode) {
        if ((gta4l_store_cut_mode == 2) && (b >= 1) && (b < 1 + records)) {
          panic("GTA4L-STORE-CUT mode=%u block=%llu", gta4l_store_cut_mode,
              (unsigned long long)b);
        }
      }
      return true;
    }
  };
  void persistFailed() { overlay.active = false; native_data_persist_state = 5; __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED); }
public:
  // Called once, before the Data volume is mounted (native_ram_block_volume_seed): open the store window, put the pages that
  // earlier boots changed back into the sparse disk, and from then on write changed pages through. The seed identity
  // (seedHash) is not affected. Returns false when a persistence mode was requested and could not be honoured; the caller
  // must then leave the Data volume unpublished so the failure can never be mistaken for a volatile but usable disk.
  // sheng-data-reset=1 or 2 starts the overlay over (the old pages are dropped, not applied); 2 also asks for Setup (BootWatchdogPolicy.c).
  static bool discardRequested() { uint32_t v = 0; return PE_parse_boot_argn("sheng-data-reset", &v, sizeof v) && (v == 1 || v == 2); }
  bool attachStore() {
    if (!gate) return false;
    IOLockLock(gate);
    if (storeAttached) { bool ok = !storeRefused; IOLockUnlock(gate); return ok; }
    storeAttached = true;
    unsigned mode = &native_ufs_store_mode ? native_ufs_store_mode() : 0;
    bool ok = true, hasSeed = (sparse.pages || isBig);
    bool hasDriver = &native_ufs_store_open && &native_ufs_store_read && &native_ufs_store_write &&
        &native_ufs_store_write_sector && &native_ufs_store_sync && &native_ufs_store_gpt_check;
    bool storeOpened = false, restored = true;
    persist::Open result = persist::Open::Failed;
    if (mode && !hasSeed) {
      native_data_persist_state = 4;
      IOLog("NativeRamBlock: persistent store refused: no Data seed\n");
    } else if (mode && !hasDriver) {
      native_data_persist_state = 4;
      IOLog("NativeRamBlock: persistent store refused: no store driver\n");
    } else if ((mode == 1u) && isBig) {
      /* Mode 1 restores the window into the RAM sparse disk. A >2 GiB seed keeps only its nonzero
       * pages (SeedDisk.h), so sparse.pages is null and the loader would dereference it. Refuse
       * instead of publishing a partly understood disk; mode 3 is the supported path. */
      native_data_persist_pages = big.bytes / 4096;
      native_data_persist_state = 4;
      IOLog("NativeRamBlock: persistent store refused: mode 1 needs a RAM seed of at most 2 GiB\n");
    } else if (mode) {
      uint64_t pages = (isBig ? big.bytes : sparse.bytes) / 4096, first = 0;
      const char *why = "";
      native_data_persist_pages = pages;
      native_data_persist_gpt = native_ufs_store_gpt_check();
      if (!native_ufs_store_open(persist::windowBlocks(pages), &first, &why)) {
        native_data_persist_state = 4;
        IOLog("NativeRamBlock: persistent store refused: %s\n", why);
      } else {
        storeOpened = true;
        native_data_persist_first_lba = first;
        uint64_t bb = persist::recordBlocks(pages);
        overlayBits = static_cast<uint8_t *>(IOMallocZero(bb * persist::kBlock));
        stage = static_cast<uint8_t *>(IOMallocZero(kStagePages * persist::kBlock));
        StoreOps ops(this);
        result = overlayBits && stage ? overlay.open(ops, pages, seedHash, mode == 1, overlayBits, discardRequested())
                                                    : persist::Open::Failed;
        native_data_persist_header = static_cast<uint32_t>(overlay.header);
        if (result == persist::Open::Failed) {
          native_data_persist_state = 4;
          overlay.active = false;
        } else if (result == persist::Open::Blank) {
          native_data_persist_state = 1;
        } else if (result == persist::Open::Fresh) {
          native_data_persist_state = 3;
          direct = (mode == 2 || mode == 3);
        } else if (mode == 2 || mode == 3) {
          // Resumed read-write: nothing is copied into RAM. The window answers for every page whose bit is set.
          direct = true;
          native_data_persist_state = 2;
        } else {
          struct Loader {
            NativeRamBlock *self;
            bool operator()(uint64_t i, const uint8_t *page) {
              if (i >= self->sparse.bytes / 4096) return false;
              if (!self->sparse.pages[i]) {
                uint8_t *fresh = static_cast<uint8_t *>(IOMallocZero(4096));
                if (!fresh) return false;
                self->sparse.pages[i] = fresh;
                self->sparse.resident += 4096;
              }
              memcpy(self->sparse.pages[i], page, 4096);
              __atomic_fetch_add(&native_data_persist_loaded, 1, __ATOMIC_RELAXED);
              return true;
            }
          } load = { this };
          if (overlay.forEachPresent(ops, load, stage, kStagePages)) {
            native_data_persist_state = mode == 1 ? 6 : 2;
            native_ram_block_resident_bytes = sparse.resident;
          } else {
            // A partly restored disk would be worse than a volatile one: the loader may already have copied pages, so the
            // volume is not published at all.
            native_data_persist_state = 4;
            overlay.active = false;
            restored = false;
          }
        }
        native_data_persist_present = overlay.present;
        native_data_persist_repaired = overlay.repaired;
        native_data_persist_gpt_after = native_ufs_store_gpt_check();
      }
    }
    if (mode) ok = persist::attachPublishes({mode, hasSeed, hasDriver, storeOpened, restored, result});
    storeRefused = !ok;
    IOLockUnlock(gate);
    return ok;
  }

  bool available() const { return online && (memory || sparse.pages || isBig) && capacity; }
  bool seedInfo(uint64_t *base,uint64_t *bytes,uint8_t hash[32]) {
    if(!gate || !base || !bytes || !hash)return false;
    IOLockLock(gate);bool ready=available();
    if(ready){*base=(sparse.pages||isBig)?0:reinterpret_cast<uint64_t>(memory);*bytes=capacity*512;memcpy(hash,seedHash,32);}
    IOLockUnlock(gate);return ready;
  }
  bool start(IOService *) override;
  void stop(IOService *) override;
  void free() override;
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("Native"); }
  char *getProductString() override { return const_cast<char *>("Owned RAM block storage"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("volatile storage; no persistent trust claim"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override {
    if (!online) return kIOReturnNotReady;
    // Every changed page is on the medium, with its bitmap bit, before its write completed (PersistOverlay.h): nothing to flush.
    return kIOReturnSuccess;
  }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors(NativeRamBlock, IOBlockStorageDevice)

bool NativeRamBlock::start(IOService *provider)
{
  if (!IOBlockStorageDevice::start(provider)) return false;
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (!map) return false;
  OSData *packed = OSDynamicCast(OSData, map->getProperty("PackedRAMDisk"));
  OSData *range = OSDynamicCast(OSData, map->getProperty("RAMDisk"));
  if(packed && range){map->release();return false;}
  if(packed)range=packed;
  bool packedInput=packed!=nullptr;
  uint64_t physical = 0, bytes = 0;
  if (range && range->getLength() == 16) {
    memcpy(&physical, range->getBytesNoCopy(), 8);
    memcpy(&bytes, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  map->release();
  // Boot memory belongs to the loader/kernel; never allocate or free it here.
  if (!bytes || bytes > 0x80000000 || (physical & 4095) || (!packedInput && (bytes & 4095)) ||
      physical < gPhysBase || bytes > gPhysSize || physical - gPhysBase > gPhysSize - bytes) return false;
  memory = reinterpret_cast<uint8_t *>(ml_static_ptovirt(physical));
  if (!memory || !(gate = IOLockAlloc()) || !(admission = IOLockAlloc())) return false;
  uint64_t logical=bytes;
  if(packedInput){
    if(!ramPackedLayout(memory,bytes,&logical))return false;
    struct ImportOps {uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}} ops;
    if(logical>0x80000000ULL){
      uint64_t nonzero=0;
      if(!seedCountNonzero(memory,bytes,&nonzero))return false;
      big.bytes=logical;big.capacity=nonzero;
      big.index=static_cast<uint64_t *>(IOMallocZero((nonzero?nonzero:1)*sizeof(uint64_t)));
      big.page=static_cast<uint8_t **>(IOMallocZero((nonzero?nonzero:1)*sizeof(uint8_t *)));
      if(!big.index||!big.page||!seedImportSparse(big,memory,bytes,ops))return false;
      isBig=true;sparse.bytes=logical;
    }else{
      sparse.bytes=logical;
      sparse.pages=static_cast<uint8_t **>(IOMallocZero((logical/4096)*sizeof(uint8_t *)));
      if(!ramSparseImport(sparse,memory,bytes,ops))return false;
    }
  }
  capacity = logical / 512;
  SHA256_CTX context;
  SHA256_Init(&context);
  if(isBig){
    seedIdentity(big,context,[](SHA256_CTX &c){SHA256_Init(&c);},[](SHA256_CTX &c,const void *p,size_t n){SHA256_Update(&c,p,n);},
                 [](SHA256_CTX &c,uint8_t *out){SHA256_Final(out,&c);},seedHash);
    memory=nullptr;
  }else{
  if(sparse.pages){
    static const uint8_t zero[4096]={};
    for(uint64_t i=0;i<logical/4096;++i)SHA256_Update(&context,sparse.pages[i]?sparse.pages[i]:zero,4096);
    memory=nullptr;
  }else SHA256_Update(&context, memory, bytes);
  SHA256_Final(seedHash, &context);
  }
  memcpy(native_ram_block_seed_sha256,seedHash,32);
  native_ram_block_bytes = logical;
  native_ram_block_sparse=(sparse.pages||isBig)?1:0;
  native_ram_block_resident_bytes=isBig?big.resident:sparse.pages?sparse.resident:logical;
  online = true;
  native_ram_block_ready = 1;
  registerService();
  return true;
}

IOReturn NativeRamBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
    IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= capacity ||
      count > capacity - block || buffer->getLength() < count * 512 ||
      (buffer->getDirection() != kIODirectionIn && buffer->getDirection() != kIODirectionOut)) return kIOReturnBadArgument;
  if (!gate) return kIOReturnNotReady;
  const uint64_t bytes = count * 512;
  const bool directionOut = buffer->getDirection() == kIODirectionOut;
  if (directionOut) {
    gateWriterWaitForReaders();
  }
  uint64_t lockBegin = mach_absolute_time(), lockWait = 0;
  uint64_t readHandoffsBefore = 0u;
  if (!directionOut) {
    readHandoffsBefore = __atomic_load_n(&native_ram_block_gate_handoffs,
        __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_ram_block_read_waiters, 1u, __ATOMIC_RELAXED);
  }
  IOLockLock(gate);
  if (!directionOut) {
    accountReadAcquire();
    accountReadWaitHandoffs(readHandoffsBefore);
  }
  absolutetime_to_nanoseconds(mach_absolute_time() - lockBegin, &lockWait);
  __atomic_fetch_add(&native_ram_block_lock_wait_ns, lockWait,
      __ATOMIC_RELAXED);
  accountLockWait(directionOut, lockWait);
  __atomic_fetch_add(directionOut ? &native_ram_block_write_bytes :
      &native_ram_block_read_bytes, bytes, __ATOMIC_RELAXED);
  uint64_t lockedAt = mach_absolute_time();
  if (!online) { accountUnlock(lockedAt, directionOut); return kIOReturnNotReady; }
  uint64_t actual;bool noMemory=false;
  if(isBig && !direct) {
    // Before the store is attached (APFS probes the disk for its volume UUID long before the kernel asks for the Data volume, which is what
    // attaches the store) a disk this size is read from its seed alone; it has no volatile mode, so writes wait.
    if(buffer->getDirection()==kIODirectionIn) {
      struct SeedReadOps {
        IOMemoryDescriptor *buffer;
        uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
      } rops={buffer};
      static const uint8_t zero[4096]={};
      uint64_t done=0,offset=block*512;
      while(done<bytes) {
        uint64_t at=offset+done,index=at/4096,skip=at&4095,n=4096-skip;
        if(n>bytes-done)n=bytes-done;
        const uint8_t *page=big.find(index);
        uint64_t got=rops.copy(done,(page?page:zero)+skip,n);
        done+=got;if(got!=n)break;
      }
      __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
      IOReturn early=done==bytes?kIOReturnSuccess:kIOReturnIOError;
      if(early)__atomic_fetch_add(&native_ram_block_failures,1,__ATOMIC_RELAXED);
      accountUnlock(lockedAt, directionOut);
      completion->action(completion->target,completion->parameter,early,done);
      return kIOReturnSuccess;
    }
    accountUnlock(lockedAt, directionOut);return kIOReturnNotReady;
  }
  if(sparse.pages||isBig){
    struct Operations {
      IOMemoryDescriptor *buffer;
      uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}
      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
    } ops={buffer};
    bool write=buffer->getDirection()==kIODirectionOut;
    if(direct){
      struct BufferOps {
        IOMemoryDescriptor *buffer;
        uint64_t base;
        uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(base+at,p,n);}
        uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(base+at,p,n);}
      } bops={buffer,0};
      StoreOps store(this);
      // A Data write used to hold this lock for its whole request, which a
      // large APFS run plus slow CMD24s can stretch to seconds; every read of
      // a persisted page then queued behind it. Commit one page per hold, so
      // the longest wait is one page commit. Reads take 8 pages at a time so
      // adjacent slots still merge into one CMD18 per 32 KiB.
      const uint32_t windowPages=write?1u:8u;
      actual=0;
      while(actual<bytes){
        if(write && directFailed)break;
        uint64_t at=block*512+actual;
        uint64_t span=(uint64_t)windowPages*persist::kBlock-(at&4095);
        if(span>bytes-actual)span=bytes-actual;
        bool storeError=false;
        bops.base=actual;
        uint64_t got=isBig?directDiskIO(big,overlay,store,stage,windowPages,write,at,span,bops,&storeError)
                          :directDiskIO(sparse,overlay,store,stage,windowPages,write,at,span,bops,&storeError);
        actual+=got;
        if(storeError){
          if(write)directFailed=true;
          native_data_persist_state=5;__atomic_fetch_add(&native_data_persist_errors,1,__ATOMIC_RELAXED);
          break;
        }
        if(got!=span||actual>=bytes)break;
        // Yield the lock, then revalidate what another request may have
        // changed: stop() can take the volume offline, and another failed
        // write latches writes closed.
        accountUnlock(lockedAt, directionOut);
        // q4: every write acquisition yields to queued readers, not only a
        // single scheduling tick on the per-page relock.
        if (write) {
          gateWriterWaitForReaders();
        }
        uint64_t waitBegin=mach_absolute_time();
        uint64_t relockHandoffs=0u;
        if (!write) {
          relockHandoffs = __atomic_load_n(&native_ram_block_gate_handoffs,
              __ATOMIC_RELAXED);
          __atomic_fetch_add(&native_ram_block_read_waiters, 1u,
              __ATOMIC_RELAXED);
        }
        IOLockLock(gate);
        if (!write) {
          accountReadAcquire();
          accountReadWaitHandoffs(relockHandoffs);
        }
        absolutetime_to_nanoseconds(mach_absolute_time()-waitBegin,&lockWait);
        __atomic_fetch_add(&native_ram_block_lock_wait_ns,lockWait,__ATOMIC_RELAXED);
        accountLockWait(directionOut,lockWait);
        lockedAt=mach_absolute_time();
        if(!online)break;
      }
      if(write && actual){__atomic_fetch_add(&native_data_persist_writes,(actual+4095)/4096,__ATOMIC_RELAXED);__atomic_fetch_add(&native_data_persist_syncs,1,__ATOMIC_RELAXED);native_data_persist_present=overlay.present;}
    } else {
    actual=ramSparseIO(sparse,write,block*512,bytes,ops,noMemory);
    }
    if(!direct && write && actual==bytes && overlay.active && !overlay.readOnly){
      StoreOps store(this);
      uint64_t firstPage=block*512/4096,lastPage=(block*512+bytes-1)/4096;
      for(uint64_t i=firstPage;i<=lastPage && overlay.active;){
        uint32_t n=0;
        while(n<kStagePages && i+n<=lastPage && sparse.pages[i+n]){memcpy(stage+(uint64_t)n*persist::kBlock,sparse.pages[i+n],persist::kBlock);++n;}
        if(!n || !overlay.writeRun(store,i,n,stage)){persistFailed();break;}
        __atomic_fetch_add(&native_data_persist_writes,n,__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_data_persist_syncs,1,__ATOMIC_RELAXED);   // one run = one durable commit
        native_data_persist_present=overlay.present;
        i+=n;
      }
    }
    if(write)__atomic_fetch_add(&native_ram_block_writes,1,__ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
    native_ram_block_resident_bytes=isBig?big.resident:sparse.resident;
  }else if (buffer->getDirection() == kIODirectionIn) {
    actual = buffer->writeBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
  } else {
    actual = buffer->readBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  }
  IOReturn status = actual == bytes ? kIOReturnSuccess : noMemory ? kIOReturnNoMemory : kIOReturnIOError;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
  accountUnlock(lockedAt, directionOut);
  completion->action(completion->target, completion->parameter, status, actual);
  return kIOReturnSuccess;
}

void NativeRamBlock::stop(IOService *provider)
{
  if (gate) { IOLockLock(gate); online = false; IOLockUnlock(gate); }
  IOBlockStorageDevice::stop(provider);
}

void NativeRamBlock::free()
{
  if (overlayBits) { IOFree(overlayBits, persist::recordBlocks(sparse.bytes / 4096) * persist::kBlock); overlayBits = nullptr; }
  if (stage) { IOFree(stage, kStagePages * persist::kBlock); stage = nullptr; }
  if (isBig) {
    for (uint64_t k = 0; k < big.count; ++k) IOFree(big.page[k], 4096);
    if (big.index) IOFree(big.index, (big.capacity ? big.capacity : 1) * sizeof(uint64_t));
    if (big.page) IOFree(big.page, (big.capacity ? big.capacity : 1) * sizeof(uint8_t *));
    big = {}; isBig = false;
  }
  if (admission) { IOLockFree(admission); admission = nullptr; }
  if (gate) { IOLockFree(gate); gate = nullptr; }
  if(sparse.pages){
    for(uint64_t i=0;i<sparse.bytes/4096;++i)if(sparse.pages[i])IOFree(sparse.pages[i],4096);
    IOFree(sparse.pages,(sparse.bytes/4096)*sizeof(uint8_t *));sparse={};
  }
  // Dense boot allocation and packed input remain owned until reboot.
  IOBlockStorageDevice::free();
}

static int selectVolumeSeed(const char *uuid, dev_t *device, char *path, size_t size,
    uint64_t *seedBase,uint64_t *seedBytes,uint8_t seedDigest[32])
{
  if (!uuid || strlen(uuid) != 36 || !device || !path || size < 6) return 0;
  *device = NODEV;
  path[0] = 0;
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity(1);
  OSString *wanted = OSString::withCString(uuid);
  if (!matching || !properties || !wanted) {
    OSSafeReleaseNULL(wanted); OSSafeReleaseNULL(properties); OSSafeReleaseNULL(matching);
    return 0;
  }
  bool ready = properties->setObject("UUID", wanted) && matching->setObject("IOPropertyMatch", properties);
  wanted->release(); properties->release();
  OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
  matching->release();
  if (!iterator) return 0;
  bool selected = false;
  unsigned matches = 0;
  dev_t candidate = NODEV;
  char candidatePath[64] = {};
  uint64_t base=0,bytes=0;uint8_t hash[32]={};
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    if (!media) continue;
    if (++matches != 1) { selected = false; break; }
    OSString *identity = OSDynamicCast(OSString, media->getProperty("UUID"));
    OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
    OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
    if (!identity || strcmp(identity->getCStringNoCopy(), uuid) || !name || !mjr || !mnr ||
        !name->getLength() || name->getLength() >= sizeof(candidatePath) - 6 || name->getLength() >= size - 6 ||
        mjr->unsigned64BitValue() > 255 || mnr->unsigned64BitValue() > 0xffffff) continue;
    unsigned depth = 0;
    for (IOService *provider = media; provider && depth++ < 64; provider = provider->getProvider()) {
      NativeRamBlock *ram = OSDynamicCast(NativeRamBlock, provider);
      if (!ram) continue;
      if (!ram->attachStore()) continue;
      if (!ram->seedInfo(&base,&bytes,hash)) continue;
      candidate = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
      snprintf(candidatePath, sizeof(candidatePath), "/dev/%s", name->getCStringNoCopy());
      selected = true;
      break;
    }
  }
  iterator->release();
  if (!selected || matches != 1) return 0;
  *device = candidate;
  strlcpy(path, candidatePath, size);
  if(seedBase)*seedBase=base;
  if(seedBytes)*seedBytes=bytes;
  if(seedDigest)memcpy(seedDigest,hash,32);
  return 1;
}

extern "C" int native_ram_block_volume_device(const char *uuid,dev_t *device,char *path,size_t size) {
  return selectVolumeSeed(uuid,device,path,size,nullptr,nullptr,nullptr);
}
// The GPU addon the loader placed after the trust caches (/chosen/memory-map/GpuAddon, scripts/make-gpu-addon.py), for the kernel's
// boot-time addon install (kern_exec.c). Boot memory, like the seed: never freed here. Returns 0 without one.
extern "C" int native_ram_block_gpu_addon(const uint8_t **data,uint64_t *bytes) {
  if(!data || !bytes)return 0;
  *data=nullptr;*bytes=0;
  IORegistryEntry *map=IORegistryEntry::fromPath("/chosen/memory-map",gIODTPlane);
  if(!map)return 0;
  OSData *range=OSDynamicCast(OSData,map->getProperty("GpuAddon"));
  uint64_t physical=0,size=0;
  if(range && range->getLength()==16){
    memcpy(&physical,range->getBytesNoCopy(),8);
    memcpy(&size,static_cast<const uint8_t *>(range->getBytesNoCopy())+8,8);
  }
  map->release();
  if(!size || size>(UINT64_C(64)<<20) || (physical&4095) || physical<gPhysBase || size>gPhysSize || physical-gPhysBase>gPhysSize-size)return 0;
  *data=reinterpret_cast<const uint8_t *>(ml_static_ptovirt(physical));
  if(!*data)return 0;
  *bytes=size;
  return 1;
}

extern "C" int native_ram_block_volume_seed(const char *uuid,dev_t *device,char *path,size_t size,
    uint64_t *base,uint64_t *bytes,uint8_t digest[32]) {
  if(!base || !bytes || !digest)return 0;
  *base=0;*bytes=0;memset(digest,0,32);
  return selectVolumeSeed(uuid,device,path,size,base,bytes,digest);
}

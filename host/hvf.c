// bend-vmm host layer: hypervisor effects for Bend on arm64, over
// Hypervisor.framework on macOS and KVM on Linux (the "Backends" section;
// everything else is shared POSIX code).
//
// One VM per process. Guest RAM is one mapping at a fixed IPA: anonymous,
// or private (copy-on-write) from the snapshot a restore starts from.
// Each vCPU lives on its own pthread, because Hypervisor.framework only
// lets the creating thread run a vCPU or touch its registers. A Bend effect
// on a vCPU posts a request to that thread and parks on the thread's pipe
// (io_wait_on), so the Bend event loop keeps serving other vCPUs while a
// guest runs. Results come back as a list of U32 words; the pure side
// decodes them (host/hvf.bend).
//
// Hypervisor.framework is opened with dlopen, so the binary links without
// extra flags; it still needs the com.apple.security.hypervisor entitlement.

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/uio.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/time.h>
#ifdef __APPLE__
#include <Hypervisor/Hypervisor.h>
#include <crt_externs.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <sys/clonefile.h>
#include <libproc.h>
#else
#include <linux/kvm.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

#define HVF_MAX_CPUS 64

#ifdef __APPLE__
#define HVF_ATIME(st) (st).st_atimespec.tv_sec
#define HVF_MTIME(st) (st).st_mtimespec.tv_sec
#define HVF_CTIME(st) (st).st_ctimespec.tv_sec
#else
#define HVF_ATIME(st) (st).st_atim.tv_sec
#define HVF_MTIME(st) (st).st_mtim.tv_sec
#define HVF_CTIME(st) (st).st_ctim.tv_sec
#endif
#define HVF_ERR      0xFFFFFFFFu

#ifdef __APPLE__
// Hypervisor.framework entry points, resolved once.
static struct {
  void* lib;
  __typeof__(&hv_vm_create) vm_create;
  __typeof__(&hv_vm_map) vm_map;
  __typeof__(&hv_vm_unmap) vm_unmap;
  __typeof__(&hv_vcpu_create) vcpu_create;
  __typeof__(&hv_vcpu_run) vcpu_run;
  __typeof__(&hv_vcpu_get_reg) get_reg;
  __typeof__(&hv_vcpu_set_reg) set_reg;
  __typeof__(&hv_vcpu_set_sys_reg) set_sys_reg;
  __typeof__(&hv_vcpu_set_vtimer_mask) set_vtimer_mask;
  __typeof__(&hv_vcpu_get_sys_reg) get_sys_reg;
  __typeof__(&hv_vcpu_get_simd_fp_reg) get_simd;
  __typeof__(&hv_vcpu_set_simd_fp_reg) set_simd;
  __typeof__(&hv_vcpu_get_vtimer_offset) get_vtimer_offset;
  __typeof__(&hv_vcpu_set_vtimer_offset) set_vtimer_offset;
  __typeof__(&hv_gic_state_create) gic_state_create;
  __typeof__(&hv_gic_state_get_size) gic_state_size;
  __typeof__(&hv_gic_state_get_data) gic_state_data;
  __typeof__(&hv_gic_set_state) gic_set_state;
  __typeof__(&hv_gic_get_icc_reg) get_icc;
  __typeof__(&hv_gic_set_icc_reg) set_icc;
  __typeof__(&hv_vcpus_exit) vcpus_exit;
  __typeof__(&hv_gic_config_create) gic_config_create;
  __typeof__(&hv_gic_config_set_distributor_base) gic_set_dist;
  __typeof__(&hv_gic_config_set_redistributor_base) gic_set_redist;
  __typeof__(&hv_gic_create) gic_create;
  __typeof__(&hv_gic_set_spi) gic_set_spi;
  __typeof__(&hv_gic_set_distributor_reg) set_dist_reg;
} hv;

static int hvf_open(void) {
  if (hv.lib) {
    return 0;
  }
  hv.lib = dlopen("/System/Library/Frameworks/Hypervisor.framework/Hypervisor", RTLD_NOW);
  if (!hv.lib) {
    return -1;
  }
#define HV_SYM(field, name) hv.field = (__typeof__(hv.field))dlsym(hv.lib, #name)
  HV_SYM(vm_create, hv_vm_create);
  HV_SYM(vm_map, hv_vm_map);
  HV_SYM(vm_unmap, hv_vm_unmap);
  HV_SYM(vcpu_create, hv_vcpu_create);
  HV_SYM(vcpu_run, hv_vcpu_run);
  HV_SYM(get_reg, hv_vcpu_get_reg);
  HV_SYM(set_reg, hv_vcpu_set_reg);
  HV_SYM(set_sys_reg, hv_vcpu_set_sys_reg);
  HV_SYM(set_vtimer_mask, hv_vcpu_set_vtimer_mask);
  HV_SYM(get_sys_reg, hv_vcpu_get_sys_reg);
  HV_SYM(get_simd, hv_vcpu_get_simd_fp_reg);
  HV_SYM(set_simd, hv_vcpu_set_simd_fp_reg);
  HV_SYM(get_vtimer_offset, hv_vcpu_get_vtimer_offset);
  HV_SYM(set_vtimer_offset, hv_vcpu_set_vtimer_offset);
  HV_SYM(gic_state_create, hv_gic_state_create);
  HV_SYM(gic_state_size, hv_gic_state_get_size);
  HV_SYM(gic_state_data, hv_gic_state_get_data);
  HV_SYM(gic_set_state, hv_gic_set_state);
  HV_SYM(get_icc, hv_gic_get_icc_reg);
  HV_SYM(set_icc, hv_gic_set_icc_reg);
  HV_SYM(vcpus_exit, hv_vcpus_exit);
  HV_SYM(gic_config_create, hv_gic_config_create);
  HV_SYM(gic_set_dist, hv_gic_config_set_distributor_base);
  HV_SYM(gic_set_redist, hv_gic_config_set_redistributor_base);
  HV_SYM(gic_create, hv_gic_create);
  HV_SYM(gic_set_spi, hv_gic_set_spi);
  HV_SYM(set_dist_reg, hv_gic_set_distributor_reg);
#undef HV_SYM
  return hv.vm_create && hv.gic_create ? 0 : -1;
}

#endif

// Guest RAM
// =========

static uint8_t* hvf_ram;
// The snapshot file guest RAM maps, copy-on-write (-1: none, RAM is
// anonymous), and RAM's
// offset in it: a restore's, or the last snapshot written (Hvf.snap_rebase).
// A new snapshot starts as its clone and writes only what changed.
static int      hvf_base_fd = -1;
static uint64_t hvf_base_off;
static int      hvf_commit_cloned; // the snapshot being written began as the base's clone
// The base is a hibernate file (Hvf.snap_rebase's private): unlinked and
// this VMM's alone, opened for writing, so Hvf.hib_update may write into it.
static int      hvf_base_private;
static uint64_t hvf_ram_base;
static uint64_t hvf_ram_size;

// An x86_64 guest sees RAM in two pieces around the 32-bit device hole:
// [0, low_max) and the rest from high (X86.low_max, X86.high_base in
// src/x86/layout.bend, by Hvf.x86_setup).
static uint64_t hvf_x86_low_max, hvf_x86_high;

// A host pointer for [gpa, gpa+len) inside RAM, or NULL.
static uint8_t* hvf_ptr(uint64_t gpa, uint64_t len) {
#if defined(__x86_64__) && !defined(__APPLE__)
  uint64_t low = hvf_ram_size < hvf_x86_low_max ? hvf_ram_size : hvf_x86_low_max;
  if (gpa >= hvf_x86_high) {
    uint64_t off = gpa - hvf_x86_high;
    if (len > hvf_ram_size - low || off > hvf_ram_size - low - len) {
      return NULL;
    }
    return hvf_ram + low + off;
  }
  if (len > low || gpa > low - len) {
    return NULL;
  }
  return hvf_ram + gpa;
#else
  if (gpa < hvf_ram_base || len > hvf_ram_size || gpa - hvf_ram_base > hvf_ram_size - len) {
    return NULL;
  }
  return hvf_ram + (gpa - hvf_ram_base);
#endif
}

// Guest RAM the VMM's own threads write (macOS). A page the host writes
// while the guest maps it is charged to the process twice (phys_footprint:
// once for the guest's mapping, once for the VMM's), and stays so until the
// VMM's mapping of it is replaced; the guest's own writes and the host's
// reads are charged once. hvf_wrote marks the 16 KiB pages a write touched,
// one bit each; Hvf.ram_settle maps every marked run again onto itself (the
// same memory, a fresh mapping: the second charge goes). hvf_ram_lock keeps
// it apart from what replaces RAM's memory (hvf_ram_drop, Hvf.snap_rebase):
// a remap takes the old mapping and puts it back in two steps.
#define HVF_HW_SHIFT 14
static _Atomic uint64_t* hvf_hw;
static pthread_mutex_t   hvf_ram_lock = PTHREAD_MUTEX_INITIALIZER;
#ifdef __APPLE__
// Writes mark every touched page. A successful balloon replacement
// removes the old charge, so forget only pages wholly replaced. Use
// atomic masks even under hvf_ram_lock: other pages in the same word
// can be written by a device at the same time.
static void hvf_track_pages(const uint8_t* p, uint64_t n, int wrote) {
  if (hvf_hw == NULL || !n || p < hvf_ram) {
    return;
  }
  uint64_t off = (uint64_t)(p - hvf_ram);
  if (off >= hvf_ram_size || n > hvf_ram_size - off) {
    return;
  }
  uint64_t mask = (1ull << HVF_HW_SHIFT) - 1;
  uint64_t i = (off + (wrote ? 0 : mask)) >> HVF_HW_SHIFT;
  uint64_t end = (off + n + (wrote ? mask : 0)) >> HVF_HW_SHIFT;
  while (i < end) {
    uint64_t w = i / 64, b = i % 64, m = end - i < 64 - b ? end - i : 64 - b;
    uint64_t bits = (m == 64 ? ~0ull : ((1ull << m) - 1)) << b;
    uint64_t marked = atomic_load_explicit(&hvf_hw[w], memory_order_relaxed) & bits;
    if (wrote && marked != bits) {
      atomic_fetch_or_explicit(&hvf_hw[w], bits, memory_order_relaxed);
    } else if (!wrote && marked) {
      atomic_fetch_and_explicit(&hvf_hw[w], ~bits, memory_order_relaxed);
    }
    i += m;
  }
}
#endif

static void hvf_wrote(const uint8_t* p, uint64_t n) {
#ifdef __APPLE__
  hvf_track_pages(p, n, 1);
#else
  (void)p;
  (void)n;
#endif
}

static uint64_t hvf_u64(Term hi, Term lo) {
  return ((uint64_t)(u32)hi << 32) | (u32)lo;
}

// A Bend list of U32 words.
static Term hvf_words(Env e, const uint32_t* w, u64 n) {
  Term xs = term_pak(CID(Nil), 0);
  for (u64 i = n; i > 0; i -= 1) {
    xs = io_node(e, CID(Con), (Term)w[i - 1], xs);
  }
  return xs;
}

// A Bend list of U32 words as an array (malloc'ed); its length in *n.
static uint32_t* hvf_u32s(Env e, Term t, u64* n) {
  u64       cap = 1024, k = 0;
  uint32_t* ws  = io_mem(malloc(cap * 4));
  while (term_aux(t) == CID(Con)) {
    Term fb[2];
    spare_free(e, cls_fit(2), ctr_take(e, t, 2, fb));
    if (k == cap) {
      cap *= 2;
      ws = io_mem(realloc(ws, cap * 4));
    }
    ws[k++] = (uint32_t)fb[0];
    t       = fb[1];
  }
  *n = k;
  return ws;
}

// vCPU threads
// ============

enum { OP_CREATE, OP_RUN, OP_SET_REG, OP_GET_REG, OP_SET_VTIMER_MASK, OP_ADVANCE_PC };

// Register writes and PC advances need no answer, so they are queued and the
// vCPU thread applies them, in order, before its next request: an MMIO exit
// costs one round trip to the vCPU thread instead of three or four.
#define HVF_QUEUE 64
typedef struct {
  int      op;
  uint64_t a, b;
} HvfQueued;

typedef struct {
  int             live;
  pthread_t       thread;
  pthread_mutex_t mu;
  pthread_cond_t  cv;
  int             pipe[2];
  _Atomic int     state;    // 0 idle, 1 a request waits, 2 its answer is ready
  _Atomic int     parked;   // the Bend side sleeps on the pipe for the answer
  _Atomic int     sleeping; // the vCPU thread sleeps on cv for a request
  int             save_pending; // snapshot notification under mu
  int             slow_run;     // previous OP_RUN parked for a long answer (Bend side)
  uint64_t        posted_ns;    // request timestamp (Bend side)
  int             op;
  uint64_t        a, b;
  uint32_t        out[20];  // the answer, in words
  u64             nout;
  HvfQueued       queue[HVF_QUEUE];
  int             nqueue;   // under mu
  int             created;  // the hv vCPU exists
  _Atomic int     gate;     // ACTIVE while running, SYNC after pause or snapshot
  int             saved_gen;
  uint64_t        pause_applied; // the part of hvf_pause_total in this vCPU's vtimer offset
  uint8_t*        saved;    // the last snapshot of this vCPU's registers
  size_t          nsaved;
  const uint8_t*  icc;      // GIC CPU registers to restore before the first run
  size_t          nicc;
  _Atomic uint32_t exits[128]; // exits by hvf_exit_bucket, for Hvf.exit_counts
#ifdef __APPLE__
  hv_vcpu_t       vcpu;
  hv_vcpu_exit_t* exit;
#else
  int             fd;       // the KVM vCPU
  struct kvm_run* run;
  pthread_t       tid;      // its thread, for kicks
  int             in_mmio;  // the last exit was KVM_EXIT_MMIO: the machine's
                            // X0 write is the load's data, its PC advance KVM's
  int             in_io;    // x86: the last exit was an IN: RAX's write is its data
#endif
} HvfCpu;

static HvfCpu hvf_cpus[HVF_MAX_CPUS] __attribute__((aligned(128)));

// BEND_VMM_TRACE: bit 1 prints every exception exit on stderr, bit 2 the
// console input, interrupt line changes and TCP holds, bit 4 staged
// transmit data, bit 8 shared-folder reads and writes, bit 16 balloon
// releases.
static int hvf_trace;

static void hvf_put64(HvfCpu* c, uint64_t v) {
  c->out[c->nout++] = (uint32_t)(v >> 32);
  c->out[c->nout++] = (uint32_t)v;
}

// An exit's raw identity, as an index for the vCPU's exit counts (the
// names are Bend's: Ctl.exit_name): 0..63 an exception's class (ESR.EC),
// 64 a vtimer, 65 canceled, 66 + KVM's exit reason, 127 anything else.
static unsigned hvf_exit_bucket(const uint32_t* o) {
  uint32_t k = o[0];
  return k == 0 ? (o[2] >> 26) & 63 : k < 3 ? 63 + k : k >= 2000 && k < 2061 ? 66 + (k - 2000) : 127;
}

// Backends
// ========
//
// The hypervisor behind a small interface, in our register numbering (0..30
// Xn, 31 PC, 32 CPSR):
//   vmb_create(gicd, gicr, ncpus)   the VM and its GICv3
//   vmb_map(host, gpa, size, prot)  guest memory (prot: VMB_R | VMB_W | VMB_X)
//   vmb_unmap(gpa, size)
//   vmb_vcpu_create(c, cpu)         on the vCPU's thread
//   vmb_get(c, r), vmb_set(c, r, v), vmb_advance_pc(c)
//   vmb_exit(c)                     runs the guest, encodes the exit (hvf_run)
//   vmb_vtimer_mask(c, on), vmb_spi(intid, level), vmb_kick(c)
//   vmb_dist_write(reg, value)      a vGIC distributor register, at its offset
//                                   (-1 where the hypervisor cannot while vCPUs run)

enum { VMB_R = 1, VMB_W = 2, VMB_X = 4 };

static uint64_t hvf_ns(void);
static inline void hvf_relax(void);

#ifdef __APPLE__

static uint64_t hvf_reg(HvfCpu* c, hv_reg_t r) {
  uint64_t v = 0;
  hv.get_reg(c->vcpu, r, &v);
  return v;
}

static hv_reg_t hvf_reg_of(uint64_t r) {
  return r <= 30 ? (hv_reg_t)(HV_REG_X0 + r) : r == 31 ? HV_REG_PC : HV_REG_CPSR;
}

static uint64_t vmb_get(HvfCpu* c, uint64_t r) {
  return hvf_reg(c, hvf_reg_of(r));
}

static int vmb_set(HvfCpu* c, uint64_t r, uint64_t v) {
  return hv.set_reg(c->vcpu, hvf_reg_of(r), v) == HV_SUCCESS ? 0 : -1;
}

static void vmb_advance_pc(HvfCpu* c) {
  hv.set_reg(c->vcpu, HV_REG_PC, hvf_reg(c, HV_REG_PC) + 4);
}

static int vmb_open(void) {
  return hvf_open();
}

static int vmb_create(uint64_t gicd, uint64_t gicr, uint32_t ncpus) {
  if (hv.vm_create(NULL) != HV_SUCCESS) {
    return 2;
  }
  hv_gic_config_t gic = hv.gic_config_create();
  if (hv.gic_set_dist(gic, gicd) != HV_SUCCESS || hv.gic_set_redist(gic, gicr) != HV_SUCCESS
      || hv.gic_create(gic) != HV_SUCCESS) {
    return 3;
  }
  return 0;
}

static int vmb_map(void* host, uint64_t gpa, uint64_t size, int prot) {
  hv_memory_flags_t fl = ((prot & VMB_R) ? HV_MEMORY_READ : 0) | ((prot & VMB_W) ? HV_MEMORY_WRITE : 0)
                         | ((prot & VMB_X) ? HV_MEMORY_EXEC : 0);
  return hv.vm_map(host, gpa, size, fl) == HV_SUCCESS ? 0 : -1;
}

static int vmb_unmap(uint64_t gpa, uint64_t size) {
  return hv.vm_unmap(gpa, size) == HV_SUCCESS ? 0 : -1;
}

static int vmb_vcpu_create(HvfCpu* c, int cpu) {
  hv_return_t r = hv.vcpu_create(&c->vcpu, &c->exit, NULL);
  if (r == HV_SUCCESS) {
    // Aff0 = cpu index; bit 31 is RES1. The GIC routes by affinity.
    r = hv.set_sys_reg(c->vcpu, HV_SYS_REG_MPIDR_EL1, (1ull << 31) | (uint64_t)cpu);
  }
  return r == HV_SUCCESS ? 0 : (int)r;
}

static int vmb_vtimer_mask(HvfCpu* c, int on) {
  return hv.set_vtimer_mask(c->vcpu, on) == HV_SUCCESS ? 0 : -1;
}

static int vmb_spi(uint32_t intid, int level) {
  return hv.gic_set_spi(intid, level) == HV_SUCCESS ? 0 : -1;
}

static int vmb_dist_write(uint32_t reg, uint64_t v) {
  return hv.set_dist_reg && hv.set_dist_reg((hv_gic_distributor_reg_t)reg, v) == HV_SUCCESS ? 0 : -1;
}

static int vmb_kick(HvfCpu* c) {
  return hv.vcpus_exit(&c->vcpu, 1) == HV_SUCCESS ? 0 : -1;
}

#elif defined(__aarch64__) // KVM on arm64

static int      kvm_fd = -1, kvm_vm = -1, kvm_gic = -1;
static size_t   kvm_run_size;
static uint32_t kvm_ncpus;

static uint64_t kvm_core(uint64_t off) {
  return KVM_REG_ARM64 | KVM_REG_SIZE_U64 | KVM_REG_ARM_CORE | (off / sizeof(uint32_t));
}

static uint64_t kvm_reg_id(uint64_t r) {
  return r <= 30 ? kvm_core(offsetof(struct kvm_regs, regs.regs) + 8 * r)
         : r == 31 ? kvm_core(offsetof(struct kvm_regs, regs.pc))
                   : kvm_core(offsetof(struct kvm_regs, regs.pstate));
}

static uint64_t vmb_get(HvfCpu* c, uint64_t r) {
  uint64_t            v   = 0;
  struct kvm_one_reg  one = {kvm_reg_id(r), (uint64_t)(uintptr_t)&v};
  ioctl(c->fd, KVM_GET_ONE_REG, &one);
  return v;
}

static int vmb_set(HvfCpu* c, uint64_t r, uint64_t v) {
  if (c->in_mmio && r == 0) {
    // the machine answers a trapped load in X0 (SRT 0, see vmb_exit): KVM
    // writes the real target register from mmio.data on the next KVM_RUN
    memcpy(c->run->mmio.data, &v, sizeof c->run->mmio.data);
    return 0;
  }
  struct kvm_one_reg one = {kvm_reg_id(r), (uint64_t)(uintptr_t)&v};
  return ioctl(c->fd, KVM_SET_ONE_REG, &one) == 0 ? 0 : -1;
}

static void vmb_advance_pc(HvfCpu* c) {
  if (!c->in_mmio) {
    vmb_set(c, 31, vmb_get(c, 31) + 4);
  }
}

static int vmb_open(void) {
  if (kvm_fd >= 0) {
    return 0;
  }
  kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
  return kvm_fd >= 0 && ioctl(kvm_fd, KVM_GET_API_VERSION, 0) == KVM_API_VERSION ? 0 : -1;
}

static void kvm_signal(int sig) {
  (void)sig;
}

static int kvm_gic_attr(uint32_t group, uint64_t attr, void* addr) {
  struct kvm_device_attr a = {0, group, attr, (uint64_t)(uintptr_t)addr};
  return ioctl(kvm_gic, KVM_SET_DEVICE_ATTR, &a);
}

// The VM's IPA space is KVM's default 40 bits, so the vCPUs must not claim
// more: ID_AA64MMFR0_EL1's PARange is clamped to 40 bits and the 52-bit
// (LPA2) granule claims dropped. A guest that believed them (edk2 does)
// would build 52-bit page tables. KVM 6.7+ lets userspace lower these
// fields before the first run; older kernels keep the host's values.
static void kvm_clamp_pa(HvfCpu* c) {
  uint64_t           v   = 0;
  struct kvm_one_reg one = {ARM64_SYS_REG(3, 0, 0, 7, 0), (uint64_t)(uintptr_t)&v};
  if (ioctl(c->fd, KVM_GET_ONE_REG, &one) != 0) {
    return;
  }
  uint64_t pa = v & 0xf, tgran16 = (v >> 20) & 0xf, tgran4 = (v >> 28) & 0xf;
  v = (v & ~0xfull) | (pa > 2 ? 2 : pa);
  if (tgran16 == 2) {
    v = (v & ~(0xfull << 20)) | (1ull << 20);
  }
  if (tgran4 == 1) {
    v &= ~(0xfull << 28);
  }
  if (ioctl(c->fd, KVM_SET_ONE_REG, &one) != 0 && (hvf_trace & 1)) {
    fprintf(stderr, "[trace] cannot clamp ID_AA64MMFR0_EL1: %s\n", strerror(errno));
  }
}

// Every vCPU exists before the vGIC initializes, so all ncpus are created
// here (their threads come later); PSCI calls go to the machine (the SMCCC
// filter), as Hypervisor.framework gives them.
static int vmb_create(uint64_t gicd, uint64_t gicr, uint32_t ncpus) {
  kvm_vm = ioctl(kvm_fd, KVM_CREATE_VM, 0);
  if (kvm_vm < 0) {
    return 2;
  }
  kvm_run_size = (size_t)ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
  struct kvm_create_device dev = {KVM_DEV_TYPE_ARM_VGIC_V3, 0, 0};
  if (ioctl(kvm_vm, KVM_CREATE_DEVICE, &dev) != 0) {
    return 3;
  }
  kvm_gic = (int)dev.fd;
  if (kvm_gic_attr(KVM_DEV_ARM_VGIC_GRP_ADDR, KVM_VGIC_V3_ADDR_TYPE_DIST, &gicd) != 0
      || kvm_gic_attr(KVM_DEV_ARM_VGIC_GRP_ADDR, KVM_VGIC_V3_ADDR_TYPE_REDIST, &gicr) != 0) {
    return 3;
  }
  struct kvm_vcpu_init init;
  if (ioctl(kvm_vm, KVM_ARM_PREFERRED_TARGET, &init) != 0) {
    return 6;
  }
  init.features[0] |= 1u << KVM_ARM_VCPU_PSCI_0_2;
  kvm_ncpus = ncpus ? ncpus : 1;
  for (uint32_t i = 0; i < kvm_ncpus && i < HVF_MAX_CPUS; i++) {
    HvfCpu* c = &hvf_cpus[i];
    c->fd     = ioctl(kvm_vm, KVM_CREATE_VCPU, (unsigned long)i);
    if (c->fd < 0 || ioctl(c->fd, KVM_ARM_VCPU_INIT, &init) != 0) {
      return 7;
    }
    c->run = mmap(NULL, kvm_run_size, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, 0);
    if (c->run == MAP_FAILED) {
      return 7;
    }
    kvm_clamp_pa(c);
  }
  uint32_t nirqs = 256; // Gic.nirqs (src/arm64/gicplan.bend)
  if (kvm_gic_attr(KVM_DEV_ARM_VGIC_GRP_NR_IRQS, 0, &nirqs) != 0
      || kvm_gic_attr(KVM_DEV_ARM_VGIC_GRP_CTRL, KVM_DEV_ARM_VGIC_CTRL_INIT, NULL) != 0) {
    return 8;
  }
#ifdef KVM_ARM_VM_SMCCC_FILTER
  struct kvm_smccc_filter psci32 = {0x84000000u, 32, KVM_SMCCC_FILTER_FWD_TO_USER, {0}};
  struct kvm_smccc_filter psci64 = {0xC4000000u, 32, KVM_SMCCC_FILTER_FWD_TO_USER, {0}};
  struct kvm_device_attr  f32    = {0, KVM_ARM_VM_SMCCC_CTRL, KVM_ARM_VM_SMCCC_FILTER, (uint64_t)(uintptr_t)&psci32};
  struct kvm_device_attr  f64    = {0, KVM_ARM_VM_SMCCC_CTRL, KVM_ARM_VM_SMCCC_FILTER, (uint64_t)(uintptr_t)&psci64};
  if (ioctl(kvm_vm, KVM_SET_DEVICE_ATTR, &f32) != 0 || ioctl(kvm_vm, KVM_SET_DEVICE_ATTR, &f64) != 0) {
    return 9;
  }
#else
  return 9;
#endif
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = kvm_signal;
  sigaction(SIGUSR1, &sa, NULL);
  return 0;
}

// Memory slots by guest base: RAM, the flash banks, the framebuffer, the
// program memory (at 2 GiB or above).
static uint32_t kvm_slot(uint64_t gpa) {
  return gpa == 0 ? 1 : gpa == 0x4000000ull ? 2 : gpa == 0x10000000ull ? 3 : gpa >= 0x80000000ull ? 4 : 0;
}

static int vmb_map(void* host, uint64_t gpa, uint64_t size, int prot) {
  struct kvm_userspace_memory_region m = {kvm_slot(gpa), (prot & VMB_W) ? 0 : KVM_MEM_READONLY, gpa, size,
                                          (uint64_t)(uintptr_t)host};
  return ioctl(kvm_vm, KVM_SET_USER_MEMORY_REGION, &m) == 0 ? 0 : -1;
}

static int vmb_unmap(uint64_t gpa, uint64_t size) {
  struct kvm_userspace_memory_region m = {kvm_slot(gpa), 0, gpa, 0, 0};
  (void)size;
  return ioctl(kvm_vm, KVM_SET_USER_MEMORY_REGION, &m) == 0 ? 0 : -1;
}

static int vmb_vcpu_create(HvfCpu* c, int cpu) {
  if ((uint32_t)cpu >= kvm_ncpus || c->fd <= 0) {
    return -1;
  }
  c->tid = pthread_self();
  // MPIDR: Aff0 = cpu index (bit 31 RES1), as the device tree numbers CPUs
  uint64_t           mpidr = (1ull << 31) | (uint64_t)cpu;
  struct kvm_one_reg one   = {ARM64_SYS_REG(3, 0, 0, 0, 5), (uint64_t)(uintptr_t)&mpidr};
  ioctl(c->fd, KVM_SET_ONE_REG, &one);
  return 0;
}

static int vmb_vtimer_mask(HvfCpu* c, int on) {
  (void)c;
  (void)on;
  return 0; // KVM drives the virtual timer itself
}

static int vmb_spi(uint32_t intid, int level) {
  struct kvm_irq_level l;
  l.irq   = (KVM_ARM_IRQ_TYPE_SPI << KVM_ARM_IRQ_TYPE_SHIFT) | intid;
  l.level = level ? 1 : 0;
  return ioctl(kvm_vm, KVM_IRQ_LINE, &l) == 0 ? 0 : -1;
}

// KVM writes its vGIC's registers only while no vCPU runs (it takes every
// vCPU's lock): not while the guest works.
static int vmb_dist_write(uint32_t reg, uint64_t v) {
  (void)reg;
  (void)v;
  return -1;
}

static int vmb_kick(HvfCpu* c) {
  if (!c->run) {
    return -1;
  }
  c->run->immediate_exit = 1;
  return pthread_kill(c->tid, SIGUSR1) == 0 ? 0 : -1;
}

#else // KVM on x86_64

// An x86_64 guest (src/x86): KVM's in-kernel local APICs, IOAPIC, PIC and
// PIT; RAM in two slots around the 32-bit device hole (hvf_ptr); MMIO and
// port IO exits to the machine. Register numbers: 0 is RAX, which is also
// where the machine answers a trapped load or IN (the exit's data, written
// back by KVM on the next KVM_RUN); the boot registers come whole from
// Hvf.x86_boot.

static int      kvm_fd = -1, kvm_vm = -1;
static size_t   kvm_run_size;
static uint32_t kvm_ncpus;
// The machine's interrupt numbers as IOAPIC pins (X86.gsi_table, by
// Hvf.x86_setup; 255: none), and the CPUID rules (Boot.cpuid_rules).
static uint8_t   kvm_gsi[256];
static int       kvm_gsi_set;
static uint32_t* kvm_cpuid_rules;
static u64       kvm_ncpuid_rules;
// The machine's other settings (X86.kvm_words): where VMX's identity map
// and TSS go, the local APIC's LINT0 and LINT1 delivery modes, the PIT's
// flags.
static uint64_t kvm_idmap, kvm_tss;
static uint32_t kvm_lint0, kvm_lint1, kvm_pit_flags;
// The PICs as firmware leaves them (X86.pic_words: the master's vector
// base and mask, the slave's).
static uint32_t kvm_pics[4];

static uint64_t vmb_get(HvfCpu* c, uint64_t r) {
  struct kvm_regs regs;
  if (r != 0 || ioctl(c->fd, KVM_GET_REGS, &regs) != 0) {
    return 0;
  }
  return regs.rax;
}

static int vmb_set(HvfCpu* c, uint64_t r, uint64_t v) {
  if (r != 0) {
    return -1;
  }
  if (c->in_mmio) {
    memcpy(c->run->mmio.data, &v, sizeof c->run->mmio.data);
    return 0;
  }
  if (c->in_io) {
    // an IN: every element of a string IN gets the answer
    uint8_t* d = (uint8_t*)c->run + c->run->io.data_offset;
    for (uint32_t i = 0; i < c->run->io.count; i++) {
      memcpy(d + (size_t)i * c->run->io.size, &v, c->run->io.size);
    }
    return 0;
  }
  struct kvm_regs regs;
  if (ioctl(c->fd, KVM_GET_REGS, &regs) != 0) {
    return -1;
  }
  regs.rax = v;
  return ioctl(c->fd, KVM_SET_REGS, &regs) == 0 ? 0 : -1;
}

static void vmb_advance_pc(HvfCpu* c) {
  (void)c; // KVM moves RIP past an MMIO access or an IN/OUT itself
}

static int vmb_open(void) {
  if (kvm_fd >= 0) {
    return 0;
  }
  kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
  return kvm_fd >= 0 && ioctl(kvm_fd, KVM_GET_API_VERSION, 0) == KVM_API_VERSION ? 0 : -1;
}

static void kvm_signal(int sig) {
  (void)sig;
}

// The CPUID KVM supports, with the rules applied for vCPU cpu (its index is
// its APIC ID).
static int kvm_cpuid(HvfCpu* c, uint32_t cpu) {
  uint32_t           n   = 256;
  struct kvm_cpuid2* cid = NULL;
  for (;;) {
    cid = io_mem(realloc(cid, sizeof *cid + n * sizeof(struct kvm_cpuid_entry2)));
    cid->nent = n;
    if (ioctl(kvm_fd, KVM_GET_SUPPORTED_CPUID, cid) == 0) {
      break;
    }
    if (errno != E2BIG || n > 4096) {
      free(cid);
      return -1;
    }
    n *= 2;
  }
  for (uint32_t i = 0; i < cid->nent; i++) {
    struct kvm_cpuid_entry2* e = &cid->entries[i];
    for (u64 k = 0; k + 5 <= kvm_ncpuid_rules; k += 5) {
      const uint32_t* r = kvm_cpuid_rules + k;
      if (r[0] != e->function || r[1] > 3) {
        continue;
      }
      uint32_t* reg = r[1] == 0 ? &e->eax : r[1] == 1 ? &e->ebx : r[1] == 2 ? &e->ecx : &e->edx;
      *reg = (*reg & ~r[2]) | r[3] | (r[4] < 32 ? cpu << r[4] : 0);
    }
  }
  int rc = ioctl(c->fd, KVM_SET_CPUID2, cid);
  free(cid);
  return rc;
}

// LINT0 and LINT1's delivery modes, as a PC's firmware leaves them
// (X86.kvm_words: ExtINT and NMI).
static int kvm_lint(HvfCpu* c) {
  struct kvm_lapic_state l;
  if (ioctl(c->fd, KVM_GET_LAPIC, &l) != 0) {
    return -1;
  }
  uint32_t lvt0, lvt1;
  memcpy(&lvt0, l.regs + 0x350, 4);
  memcpy(&lvt1, l.regs + 0x360, 4);
  lvt0 = (lvt0 & ~0x700u) | ((kvm_lint0 & 7u) << 8);
  lvt1 = (lvt1 & ~0x700u) | ((kvm_lint1 & 7u) << 8);
  memcpy(l.regs + 0x350, &lvt0, 4);
  memcpy(l.regs + 0x360, &lvt1, 4);
  return ioctl(c->fd, KVM_SET_LAPIC, &l);
}

// The VM, its in-kernel interrupt controllers and timer, and every vCPU
// (an AP waits in the kernel for the boot CPU's INIT and SIPI).
static int vmb_create(uint64_t gicd, uint64_t gicr, uint32_t ncpus) {
  (void)gicd;
  (void)gicr;
  kvm_vm = ioctl(kvm_fd, KVM_CREATE_VM, 0);
  if (kvm_vm < 0) {
    return 2;
  }
  kvm_run_size = (size_t)ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
  // the TSS and identity map VMX needs, in the hole below 4 GiB
  uint64_t idmap = kvm_idmap;
  if (!kvm_gsi_set || ioctl(kvm_vm, KVM_SET_IDENTITY_MAP_ADDR, &idmap) != 0
      || ioctl(kvm_vm, KVM_SET_TSS_ADDR, (unsigned long)kvm_tss) != 0) {
    return 3;
  }
  if (ioctl(kvm_vm, KVM_CREATE_IRQCHIP, 0) != 0) {
    return 3;
  }
  // the PICs initialized and masked, as firmware leaves them
  for (uint32_t chip = 0; chip < 2; chip++) {
    struct kvm_irqchip ch;
    memset(&ch, 0, sizeof ch);
    ch.chip_id = chip;
    if (ioctl(kvm_vm, KVM_GET_IRQCHIP, &ch) != 0) {
      return 3;
    }
    ch.chip.pic.irq_base   = (uint8_t)kvm_pics[2 * chip];
    ch.chip.pic.imr        = (uint8_t)kvm_pics[2 * chip + 1];
    ch.chip.pic.init_state = 0;
    if (ioctl(kvm_vm, KVM_SET_IRQCHIP, &ch) != 0) {
      return 3;
    }
  }
  struct kvm_pit_config pit;
  memset(&pit, 0, sizeof pit);
  pit.flags = kvm_pit_flags;
  if (ioctl(kvm_vm, KVM_CREATE_PIT2, &pit) != 0) {
    return 3;
  }
  kvm_ncpus = ncpus ? ncpus : 1;
  for (uint32_t i = 0; i < kvm_ncpus && i < HVF_MAX_CPUS; i++) {
    HvfCpu* c = &hvf_cpus[i];
    c->fd     = ioctl(kvm_vm, KVM_CREATE_VCPU, (unsigned long)i);
    if (c->fd < 0) {
      return 7;
    }
    c->run = mmap(NULL, kvm_run_size, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, 0);
    if (c->run == MAP_FAILED) {
      return 7;
    }
    if (kvm_cpuid(c, i) != 0) {
      return 8;
    }
    if (kvm_lint(c) != 0) {
      return 9;
    }
  }
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = kvm_signal;
  sigaction(SIGUSR1, &sa, NULL);
  return 0;
}

// RAM: [0, low) in slot 1 and the rest at 4 GiB in slot 4 (hvf_ptr's map);
// nothing else maps on x86 (no flash, no framebuffer).
static int kvm_region(uint32_t slot, uint64_t gpa, uint64_t size, void* host, int prot) {
  struct kvm_userspace_memory_region m = {slot, (prot & VMB_W) ? 0 : KVM_MEM_READONLY, gpa, size,
                                          (uint64_t)(uintptr_t)host};
  return ioctl(kvm_vm, KVM_SET_USER_MEMORY_REGION, &m) == 0 ? 0 : -1;
}

static int vmb_map(void* host, uint64_t gpa, uint64_t size, int prot) {
  if (gpa != 0) {
    return -1;
  }
  uint64_t low = size < hvf_x86_low_max ? size : hvf_x86_low_max;
  if (kvm_region(1, 0, low, host, prot) != 0) {
    return -1;
  }
  return size > low ? kvm_region(4, hvf_x86_high, size - low, (uint8_t*)host + low, prot) : 0;
}

static int vmb_unmap(uint64_t gpa, uint64_t size) {
  if (gpa != 0) {
    return -1;
  }
  int rc = kvm_region(1, 0, 0, NULL, VMB_W);
  return size > hvf_x86_low_max ? rc | kvm_region(4, hvf_x86_high, 0, NULL, VMB_W) : rc;
}

static int vmb_vcpu_create(HvfCpu* c, int cpu) {
  if ((uint32_t)cpu >= kvm_ncpus || c->fd <= 0) {
    return -1;
  }
  c->tid = pthread_self();
  return 0;
}

static int vmb_vtimer_mask(HvfCpu* c, int on) {
  (void)c;
  (void)on;
  return 0;
}

// The machine's INTID as an IOAPIC pin (KVM_IRQ_LINE takes a GSI).
static int vmb_spi(uint32_t intid, int level) {
  if (!kvm_gsi_set || intid >= sizeof kvm_gsi || kvm_gsi[intid] == 255) {
    return -1;
  }
  struct kvm_irq_level l;
  l.irq   = kvm_gsi[intid];
  l.level = level ? 1 : 0;
  return ioctl(kvm_vm, KVM_IRQ_LINE, &l) == 0 ? 0 : -1;
}

// No GIC here: the IOAPIC's pins route as the guest programs them.
static int vmb_dist_write(uint32_t reg, uint64_t v) {
  (void)reg;
  (void)v;
  return -1;
}

static int vmb_kick(HvfCpu* c) {
  if (!c->run) {
    return -1;
  }
  c->run->immediate_exit = 1;
  return pthread_kill(c->tid, SIGUSR1) == 0 ? 0 : -1;
}
#endif

// Applies one queued register write or PC advance.
static void hvf_apply(HvfCpu* c, HvfQueued* q) {
  if (q->op == OP_SET_REG) {
    vmb_set(c, q->a, q->b);
  } else if (q->op == OP_ADVANCE_PC) {
    vmb_advance_pc(c);
  }
}

// Pause, snapshots and restore
// =============================
//
// A paused VM keeps every vCPU out of the guest: a vCPU about to run waits at
// a gate, and pause kicks the running ones out (hv_vcpus_exit). While paused
// the guest's virtual counter stands still: resume adds the pause's length to
// a total, and every vCPU, before it next runs, moves its vtimer offset by
// whatever part of that total it has not applied yet. So every vCPU's counter
// moves by the same amount, whether or not it waited at the gate (a vCPU busy
// in an exit through a whole pause applies it later), and the counters stay
// in step. A snapshot asks each vCPU thread to save its own registers (only
// the owning thread may read them) and waits for all.

static pthread_mutex_t hvf_gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  hvf_gate_cv = PTHREAD_COND_INITIALIZER;
static int             hvf_paused;
static uint64_t        hvf_pause_start; // the host clock at pause (mach_absolute_time on macOS)
static uint64_t        hvf_pause_total; // the length of every pause so far, in the same units
static int             hvf_save_gen;    // bumped by each snapshot
static int             hvf_saving;      // vCPU threads still to save

// Each vCPU owns its fast path. While holding hvf_gate_mu, pause and
// snapshot set SYNC even on idle and not-yet-created vCPUs. Entry either
// wins the CAS first and is counted, or must take the lock. Only the
// owner can clear SYNC, under the lock after servicing pending work.
enum { HVF_GATE_ACTIVE = 1, HVF_GATE_SYNC = 2 };

static void hvf_gate_sync(void) {
  for (int i = 0; i < HVF_MAX_CPUS; i++) {
    atomic_fetch_or(&hvf_cpus[i].gate, HVF_GATE_SYNC);
  }
}

// Once paused, no new entries are possible and the count only falls.
static uint32_t hvf_running(void) {
  uint32_t running = 0;
  for (int i = 0; i < HVF_MAX_CPUS; i++) {
    running += atomic_load(&hvf_cpus[i].gate) & HVF_GATE_ACTIVE;
  }
  return running;
}

// What a snapshot keeps, as the VMM hands it over at startup
// (Hvf.snap_plans): the register keys a Hypervisor.framework vCPU saves, in
// order (src/arm64/regplan.bend), and the vGIC replay a KVM snapshot reads
// (src/arm64/gicplan.bend: steps of [op, group, width, attr hi, attr lo]).
static uint32_t* hvf_reg_plan;
static u64       hvf_nreg_plan;
static uint32_t* hvf_gic_plan;
static u64       hvf_ngic_plan;

#ifdef __APPLE__


// A vCPU's registers as entries {u32 key, u64 value}, one per key of the
// plan (src/arm64/regplan.bend says what each key names); a register this
// macOS lacks fails to read and is left out.
typedef struct {
  uint32_t key;
  uint64_t val;
} __attribute__((packed)) HvfRegEntry;

static void hvf_save_regs(HvfCpu* c) {
  HvfRegEntry* e = io_mem(malloc((hvf_nreg_plan ? hvf_nreg_plan : 1) * sizeof *e));
  size_t       n = 0;
  for (u64 i = 0; i < hvf_nreg_plan; i++) {
    uint32_t key = hvf_reg_plan[i], kind = key >> 16, id = key & 0xffff;
    uint64_t v  = 0;
    int      ok = 1;
    if (kind == 1) {
      v = hvf_reg(c, (hv_reg_t)id);
    } else if (kind == 2) {
      ok = hv.get_sys_reg(c->vcpu, (hv_sys_reg_t)id, &v) == HV_SUCCESS;
    } else if (kind == 3 && id < 64) {
      hv_simd_fp_uchar16_t q;
      uint64_t             half[2] = {0, 0};
      if (hv.get_simd(c->vcpu, (hv_simd_fp_reg_t)(HV_SIMD_FP_REG_Q0 + id / 2), &q) == HV_SUCCESS) {
        memcpy(half, &q, 16);
      }
      v = half[id & 1];
    } else if (kind == 5) {
      ok = hv.get_icc && hv.get_icc(c->vcpu, (hv_gic_icc_reg_t)id, &v) == HV_SUCCESS;
    } else if (kind == 4) {
      uint64_t off = 0;
      hv.get_vtimer_offset(c->vcpu, &off);
      v = mach_absolute_time() - off;
    } else {
      ok = 0;
    }
    if (ok) {
      e[n++] = (HvfRegEntry){key, v};
    }
  }
  free(c->saved);
  c->saved  = (uint8_t*)e;
  c->nsaved = n * sizeof *e;
}

// The host clock a restore counts from: one instant for every vCPU, so their
// virtual counters come back in step (set when the snapshot is opened).
static uint64_t hvf_restore_now;

static void hvf_load_regs(HvfCpu* c, const uint8_t* blob, size_t size) {
  const HvfRegEntry* e = (const HvfRegEntry*)blob;
  size_t             n = size / sizeof *e;
  uint64_t           half[64] = {0};
  for (size_t i = 0; i < n; i++) {
    uint32_t kind = e[i].key >> 16, id = e[i].key & 0xffff;
    if (kind == 1) {
      hv.set_reg(c->vcpu, (hv_reg_t)id, e[i].val);
    } else if (kind == 2) {
      hv.set_sys_reg(c->vcpu, (hv_sys_reg_t)id, e[i].val);
    } else if (kind == 3 && id < 64) {
      half[id] = e[i].val;
    } else if (kind == 4) {
      // continue the guest's virtual count from where it was
      hv.set_vtimer_offset(c->vcpu, hvf_restore_now - e[i].val);
    }
  }
  for (uint32_t q = 0; q < 32; q++) {
    hv_simd_fp_uchar16_t v;
    memcpy(&v, &half[2 * q], 16);
    hv.set_simd(c->vcpu, (hv_simd_fp_reg_t)(HV_SIMD_FP_REG_Q0 + q), v);
  }
}

// The in-kernel GIC's state, as Hypervisor.framework serializes it.
static void vmb_gic_save(uint8_t** out, size_t* nout) {
  void*          gic  = NULL;
  size_t         ngic = 0;
  hv_gic_state_t st   = hv.gic_state_create ? hv.gic_state_create() : NULL;
  if (st && hv.gic_state_size(st, &ngic) == HV_SUCCESS) {
    gic = io_mem(malloc(ngic ? ngic : 1));
    if (hv.gic_state_data(st, gic) != HV_SUCCESS) {
      ngic = 0;
    }
  }
#if !defined(__OBJC__) || !__has_feature(objc_arc)
  if (st) {
    os_release(st);
  }
#else
  st = nil; // ARC releases it
#endif
  *out  = gic;
  *nout = ngic;
}

static int vmb_gic_restore(const uint8_t* blob, size_t size) {
  return hv.gic_set_state && hv.gic_set_state(blob, size) == HV_SUCCESS ? 0 : -1;
}

#define HVF_HYPERVISOR 0 // Snapf.version: 0 Hypervisor.framework

#elif defined(__aarch64__)

// A vCPU's registers as KVM lists them (KVM_GET_REG_LIST): entries
// {u64 id, value}, each value as wide as its id says (KVM_REG_SIZE). A load
// trapped as MMIO completes first (KVM_RUN with immediate_exit writes the
// answer into its register), so the snapshot holds the finished exit.
static size_t kvm_reg_size(uint64_t id) {
  return (size_t)1 << ((id & KVM_REG_SIZE_MASK) >> KVM_REG_SIZE_SHIFT);
}

static void hvf_save_regs(HvfCpu* c) {
  free(c->saved);
  c->saved  = NULL;
  c->nsaved = 0;
  if (c->in_mmio) {
    c->run->immediate_exit = 1;
    ioctl(c->fd, KVM_RUN, 0);
    c->run->immediate_exit = 0;
    c->in_mmio             = 0;
  }
  struct kvm_reg_list probe = {0};
  ioctl(c->fd, KVM_GET_REG_LIST, &probe); // E2BIG, with the count
  struct kvm_reg_list* list = io_mem(malloc(sizeof *list + probe.n * sizeof(uint64_t)));
  list->n                   = probe.n;
  if (ioctl(c->fd, KVM_GET_REG_LIST, list) != 0) {
    free(list);
    return;
  }
  size_t   cap = 0, n = 0;
  for (uint64_t i = 0; i < list->n; i++) {
    cap += 8 + kvm_reg_size(list->reg[i]);
  }
  uint8_t* b = io_mem(malloc(cap ? cap : 1));
  for (uint64_t i = 0; i < list->n; i++) {
    uint64_t           id  = list->reg[i];
    size_t             sz  = kvm_reg_size(id);
    struct kvm_one_reg one = {id, (uint64_t)(uintptr_t)(b + n + 8)};
    if (sz <= 256 && ioctl(c->fd, KVM_GET_ONE_REG, &one) == 0) {
      memcpy(b + n, &id, 8);
      n += 8 + sz;
    }
  }
  free(list);
  c->saved  = b;
  c->nsaved = n;
}

// Sets every saved register; KVM refuses the few it keeps fixed (some ID
// registers), which already hold the saved values on the same host.
static void hvf_load_regs(HvfCpu* c, const uint8_t* blob, size_t size) {
  for (size_t at = 0; at + 8 <= size;) {
    uint64_t id;
    memcpy(&id, blob + at, 8);
    size_t sz = kvm_reg_size(id);
    if (at + 8 + sz > size) {
      break;
    }
    uint8_t            v[256];
    if (sz > sizeof v) {
      break; // no register is wider (the save side keeps to 256 bytes)
    }
    memcpy(v, blob + at + 8, sz);
    struct kvm_one_reg one = {id, (uint64_t)(uintptr_t)v};
    ioctl(c->fd, KVM_SET_ONE_REG, &one);
    at += 8 + sz;
  }
}

// The vGIC's state as a replay (src/arm64/gicplan.bend decides what and in
// what order): entries {u32 group, u32 width, u64 attr, u64 value}, written
// back in order with KVM_SET_DEVICE_ATTR.
typedef struct {
  uint32_t group, width;
  uint64_t attr, val;
} __attribute__((packed)) KvmGicEntry;

typedef struct {
  KvmGicEntry* e;
  size_t       n, cap;
} KvmGicSave;

static void kvm_gic_put(KvmGicSave* g, uint32_t group, uint32_t width, uint64_t attr, uint64_t val) {
  if (g->n == g->cap) {
    g->cap = g->cap ? g->cap * 2 : 512;
    g->e   = io_mem(realloc(g->e, g->cap * sizeof *g->e));
  }
  g->e[g->n++] = (KvmGicEntry){group, width, attr, val};
}

// Carries out the plan: op 0 reads the register into the replay (one KVM
// does not have is left out), op 1 replays all ones.
static void vmb_gic_save(uint8_t** out, size_t* nout) {
  KvmGicSave g = {0};
  for (u64 i = 0; i + 5 <= hvf_ngic_plan; i += 5) {
    const uint32_t* s    = hvf_gic_plan + i;
    uint64_t        attr = ((uint64_t)s[3] << 32) | s[4], v = 0;
    if (s[0] == 1) {
      kvm_gic_put(&g, s[1], s[2], attr, 0xffffffffu);
      continue;
    }
    struct kvm_device_attr a = {0, s[1], attr, (uint64_t)(uintptr_t)&v};
    if (ioctl(kvm_gic, KVM_GET_DEVICE_ATTR, &a) == 0) {
      kvm_gic_put(&g, s[1], s[2], attr, s[2] == 4 ? (uint32_t)v : v);
    }
  }
  *out  = (uint8_t*)g.e;
  *nout = g.n * sizeof *g.e;
}

static int vmb_gic_restore(const uint8_t* blob, size_t size) {
  const KvmGicEntry* e   = (const KvmGicEntry*)blob;
  int                bad = 0;
  for (size_t i = 0; i < size / sizeof *e; i++) {
    uint64_t               v32 = (uint32_t)e[i].val, v64 = e[i].val;
    struct kvm_device_attr a   = {0, e[i].group, e[i].attr, (uint64_t)(uintptr_t)(e[i].width == 4 ? &v32 : &v64)};
    if (ioctl(kvm_gic, KVM_SET_DEVICE_ATTR, &a) != 0) {
      if (bad++ == 0 || (hvf_trace & 1)) {
        fprintf(stderr, "bend-vmm: vGIC restore: group %u attr %#llx: %s\n", e[i].group, (unsigned long long)e[i].attr,
                strerror(errno));
        for (uint32_t c = 0; bad == 1 && c < kvm_ncpus; c++) {
          uint64_t           mp  = 0;
          struct kvm_one_reg one = {ARM64_SYS_REG(3, 0, 0, 0, 5), (uint64_t)(uintptr_t)&mp};
          int                r   = ioctl(hvf_cpus[c].fd, KVM_GET_ONE_REG, &one);
          fprintf(stderr, "bend-vmm:   vCPU %u (fd %d): MPIDR %#llx (%d)\n", c, hvf_cpus[c].fd, (unsigned long long)mp, r);
        }
      }
    }
  }
  return bad;
}

#define HVF_HYPERVISOR 1 // Snapf.version: 1 KVM

#else

// An x86_64 snapshot: KVM's state structures as entries {u32 kind, u32
// length, bytes}, in the order of Bend's plans (Hvf.snap_plans: X86.cpu_plan
// for each vCPU, X86.vm_plan for the VM), which is the order a restore
// applies them. Kinds (src/x86/layout.bend says which and in what order):
//   1 regs, 2 sregs, 3 xsave, 4 xcrs, 5 MSRs (KVM_GET_MSR_INDEX_LIST's,
//   those KVM reads), 6 the local APIC, 7 the run state (mp_state),
//   8 pending events, 9 debug registers;
//   20 21 the PICs, 22 the IOAPIC, 23 the PIT, 24 KVM's clock, 25 the
//   port machine's words (Hvf.x86_pio_put).
typedef struct {
  uint8_t* b;
  size_t   n, cap;
} KvmBlob;

static void kvm_blob_put(KvmBlob* x, uint32_t kind, const void* p, uint32_t len) {
  if (x->n + 8 + len > x->cap) {
    x->cap = (x->n + 8 + len) * 2;
    x->b   = io_mem(realloc(x->b, x->cap));
  }
  memcpy(x->b + x->n, &kind, 4);
  memcpy(x->b + x->n + 4, &len, 4);
  memcpy(x->b + x->n + 8, p, len);
  x->n += 8 + len;
}

static struct kvm_msr_list* kvm_msr_index;

static struct kvm_msr_list* kvm_msrs_known(void) {
  if (!kvm_msr_index) {
    struct kvm_msr_list probe = {0};
    ioctl(kvm_fd, KVM_GET_MSR_INDEX_LIST, &probe); // E2BIG, with the count
    kvm_msr_index    = io_mem(malloc(sizeof *kvm_msr_index + probe.nmsrs * sizeof(uint32_t)));
    kvm_msr_index->nmsrs = probe.nmsrs;
    if (ioctl(kvm_fd, KVM_GET_MSR_INDEX_LIST, kvm_msr_index) != 0) {
      kvm_msr_index->nmsrs = 0;
    }
  }
  return kvm_msr_index;
}

// KVM_GET_MSRS and KVM_SET_MSRS stop at the first MSR they refuse: the rest
// go on from the one after it. Answers how many of the n entries took.
static uint32_t kvm_msrs_io(HvfCpu* c, unsigned long req, struct kvm_msr_entry* e, uint32_t n, struct kvm_msr_entry* ok) {
  struct kvm_msrs* m = io_mem(malloc(sizeof *m + n * sizeof *e));
  uint32_t         k = 0;
  for (uint32_t at = 0; at < n;) {
    m->nmsrs = n - at;
    m->pad   = 0;
    memcpy(m->entries, e + at, (n - at) * sizeof *e);
    int r = ioctl(c->fd, req, m);
    if (r < 0) {
      break;
    }
    memcpy(ok + k, m->entries, (size_t)r * sizeof *e);
    k += (uint32_t)r;
    at += (uint32_t)r + 1; // past the refused one
  }
  free(m);
  return k;
}

static void hvf_save_regs(HvfCpu* c) {
  free(c->saved);
  c->saved  = NULL;
  c->nsaved = 0;
  if (c->in_mmio || c->in_io) {
    // finish the trapped access first (KVM writes the IN's or the load's
    // answer back): the snapshot holds the finished exit
    c->run->immediate_exit = 1;
    ioctl(c->fd, KVM_RUN, 0);
    c->run->immediate_exit = 0;
    c->in_mmio = c->in_io = 0;
  }
  KvmBlob x = {0};
  for (u64 i = 0; i < hvf_nreg_plan; i++) {
    uint32_t kind = hvf_reg_plan[i];
    union {
      struct kvm_regs        regs;
      struct kvm_sregs       sregs;
      struct kvm_xsave       xsave;
      struct kvm_xcrs        xcrs;
      struct kvm_lapic_state lapic;
      struct kvm_mp_state    mp;
      struct kvm_vcpu_events ev;
      struct kvm_debugregs   dbg;
    } u;
    memset(&u, 0, sizeof u);
    int r = -1;
    switch (kind) {
      case 1: r = ioctl(c->fd, KVM_GET_REGS, &u.regs); if (!r) kvm_blob_put(&x, kind, &u.regs, sizeof u.regs); break;
      case 2: r = ioctl(c->fd, KVM_GET_SREGS, &u.sregs); if (!r) kvm_blob_put(&x, kind, &u.sregs, sizeof u.sregs); break;
      case 3: r = ioctl(c->fd, KVM_GET_XSAVE, &u.xsave); if (!r) kvm_blob_put(&x, kind, &u.xsave, sizeof u.xsave); break;
      case 4: r = ioctl(c->fd, KVM_GET_XCRS, &u.xcrs); if (!r) kvm_blob_put(&x, kind, &u.xcrs, sizeof u.xcrs); break;
      case 6: r = ioctl(c->fd, KVM_GET_LAPIC, &u.lapic); if (!r) kvm_blob_put(&x, kind, &u.lapic, sizeof u.lapic); break;
      case 7: r = ioctl(c->fd, KVM_GET_MP_STATE, &u.mp); if (!r) kvm_blob_put(&x, kind, &u.mp, sizeof u.mp); break;
      case 8: r = ioctl(c->fd, KVM_GET_VCPU_EVENTS, &u.ev); if (!r) kvm_blob_put(&x, kind, &u.ev, sizeof u.ev); break;
      case 9: r = ioctl(c->fd, KVM_GET_DEBUGREGS, &u.dbg); if (!r) kvm_blob_put(&x, kind, &u.dbg, sizeof u.dbg); break;
      case 5: {
        struct kvm_msr_list*  l  = kvm_msrs_known();
        uint32_t              n  = l->nmsrs;
        struct kvm_msr_entry* e  = io_mem(calloc(n ? n : 1, sizeof *e));
        struct kvm_msr_entry* ok = io_mem(calloc(n ? n : 1, sizeof *e));
        for (uint32_t k = 0; k < n; k++) {
          e[k].index = l->indices[k];
        }
        uint32_t got = kvm_msrs_io(c, KVM_GET_MSRS, e, n, ok);
        kvm_blob_put(&x, kind, ok, got * (uint32_t)sizeof *ok);
        free(e);
        free(ok);
        r = 0;
        break;
      }
    }
    if (r != 0 && (hvf_trace & 1)) {
      fprintf(stderr, "[trace] snapshot: vCPU state %u: %s\n", kind, strerror(errno));
    }
  }
  c->saved  = x.b;
  c->nsaved = x.n;
}

// Sets every saved entry, in the blob's order (the plan's).
static void hvf_load_regs(HvfCpu* c, const uint8_t* blob, size_t size) {
  for (size_t at = 0; at + 8 <= size;) {
    uint32_t kind, len;
    memcpy(&kind, blob + at, 4);
    memcpy(&len, blob + at + 4, 4);
    if (len > size - at - 8) {
      break;
    }
    const uint8_t* p = blob + at + 8;
    at += 8 + len;
    union {
      struct kvm_regs        regs;
      struct kvm_sregs       sregs;
      struct kvm_xsave       xsave;
      struct kvm_xcrs        xcrs;
      struct kvm_lapic_state lapic;
      struct kvm_mp_state    mp;
      struct kvm_vcpu_events ev;
      struct kvm_debugregs   dbg;
    } u;
    int r = 0;
#define KVM_SET_ONE(K, F, REQ)                            \
  case K:                                                 \
    if (len == sizeof u.F) {                              \
      memcpy(&u.F, p, len);                               \
      r = ioctl(c->fd, REQ, &u.F);                        \
    }                                                     \
    break;
    switch (kind) {
      KVM_SET_ONE(1, regs, KVM_SET_REGS)
      KVM_SET_ONE(2, sregs, KVM_SET_SREGS)
      KVM_SET_ONE(3, xsave, KVM_SET_XSAVE)
      KVM_SET_ONE(4, xcrs, KVM_SET_XCRS)
      KVM_SET_ONE(6, lapic, KVM_SET_LAPIC)
      KVM_SET_ONE(7, mp, KVM_SET_MP_STATE)
      KVM_SET_ONE(8, ev, KVM_SET_VCPU_EVENTS)
      KVM_SET_ONE(9, dbg, KVM_SET_DEBUGREGS)
      case 5: {
        uint32_t              n  = len / (uint32_t)sizeof(struct kvm_msr_entry);
        struct kvm_msr_entry* e  = io_mem(malloc((n ? n : 1) * sizeof *e));
        struct kvm_msr_entry* ok = io_mem(malloc((n ? n : 1) * sizeof *e));
        memcpy(e, p, (size_t)n * sizeof *e);
        uint32_t set = kvm_msrs_io(c, KVM_SET_MSRS, e, n, ok);
        if (set != n && (hvf_trace & 1)) {
          fprintf(stderr, "[trace] restore: %u of %u MSRs set\n", set, n);
        }
        free(e);
        free(ok);
        break;
      }
    }
#undef KVM_SET_ONE
    if (r != 0) {
      fprintf(stderr, "bend-vmm: restore: vCPU state %u: %s\n", kind, strerror(errno));
    }
  }
}

// The port machine's words (Hvf.x86_pio_put), saved with the VM.
static uint32_t* kvm_pio;
static u64       kvm_npio;

static void vmb_gic_save(uint8_t** out, size_t* nout) {
  KvmBlob x = {0};
  for (u64 i = 0; i < hvf_ngic_plan; i++) {
    uint32_t kind = hvf_gic_plan[i];
    if (kind >= 20 && kind <= 22) {
      struct kvm_irqchip ch;
      memset(&ch, 0, sizeof ch);
      ch.chip_id = kind - 20;
      if (ioctl(kvm_vm, KVM_GET_IRQCHIP, &ch) == 0) {
        kvm_blob_put(&x, kind, &ch, sizeof ch);
      }
    } else if (kind == 23) {
      struct kvm_pit_state2 pit;
      if (ioctl(kvm_vm, KVM_GET_PIT2, &pit) == 0) {
        kvm_blob_put(&x, kind, &pit, sizeof pit);
      }
    } else if (kind == 24) {
      struct kvm_clock_data clk;
      memset(&clk, 0, sizeof clk);
      if (ioctl(kvm_vm, KVM_GET_CLOCK, &clk) == 0) {
        kvm_blob_put(&x, kind, &clk, sizeof clk);
      }
    } else if (kind == 25) {
      kvm_blob_put(&x, kind, kvm_pio ? (const void*)kvm_pio : (const void*)"", (uint32_t)(kvm_npio * 4));
    }
  }
  *out  = x.b;
  *nout = x.n;
}

static int vmb_gic_restore(const uint8_t* blob, size_t size) {
  int bad = 0;
  for (size_t at = 0; at + 8 <= size;) {
    uint32_t kind, len;
    memcpy(&kind, blob + at, 4);
    memcpy(&len, blob + at + 4, 4);
    if (len > size - at - 8) {
      return -1;
    }
    const uint8_t* p = blob + at + 8;
    at += 8 + len;
    int r = 0;
    if (kind >= 20 && kind <= 22 && len == sizeof(struct kvm_irqchip)) {
      struct kvm_irqchip ch;
      memcpy(&ch, p, len);
      r = ioctl(kvm_vm, KVM_SET_IRQCHIP, &ch);
    } else if (kind == 23 && len == sizeof(struct kvm_pit_state2)) {
      struct kvm_pit_state2 pit;
      memcpy(&pit, p, len);
      r = ioctl(kvm_vm, KVM_SET_PIT2, &pit);
    } else if (kind == 24 && len == sizeof(struct kvm_clock_data)) {
      struct kvm_clock_data clk;
      memcpy(&clk, p, len);
      clk.flags = 0; // the saved count, as it was (not adjusted by real time)
      r = ioctl(kvm_vm, KVM_SET_CLOCK, &clk);
    } else if (kind == 25) {
      free(kvm_pio);
      kvm_npio = len / 4;
      kvm_pio  = io_mem(malloc(len ? len : 4));
      memcpy(kvm_pio, p, (size_t)kvm_npio * 4);
    }
    if (r != 0) {
      fprintf(stderr, "bend-vmm: restore: VM state %u: %s\n", kind, strerror(errno));
      bad = 1;
    }
  }
  return bad ? -1 : 0;
}

#define HVF_HYPERVISOR 2 // Snapf.version: 3 KVM on x86_64
#endif

// Saves this vCPU's registers when a snapshot asked for them. Called by the
// vCPU's own thread wherever it waits.
static void hvf_service(HvfCpu* c) {
  pthread_mutex_lock(&hvf_gate_mu);
  int want = c->created && c->saved_gen != hvf_save_gen;
  int gen  = hvf_save_gen;
  pthread_mutex_unlock(&hvf_gate_mu);
  if (!want) {
    return;
  }
  // apply queued register writes first: the machine has already handled the
  // exit they finish, so the snapshot must include them
  pthread_mutex_lock(&c->mu);
  HvfQueued q[HVF_QUEUE];
  int       nq = c->nqueue;
  memcpy(q, c->queue, sizeof(HvfQueued) * (size_t)nq);
  c->nqueue = 0;
  pthread_mutex_unlock(&c->mu);
  for (int i = 0; i < nq; i++) {
    hvf_apply(c, &q[i]);
  }
  hvf_save_regs(c);
  pthread_mutex_lock(&hvf_gate_mu);
  c->saved_gen = gen;
  hvf_saving--;
  pthread_cond_broadcast(&hvf_gate_cv);
  pthread_mutex_unlock(&hvf_gate_mu);
}

// A snapshot being restored: per-vCPU register blobs, the GIC state and the
// machine words, read by Hvf.snap_load where src/vmm/snapfile.bend lays them
// out; RAM maps straight from the file (fd).
static struct {
  int       active;
  int       fd;
  uint32_t  ncpus;
  uint64_t  ram_base, ram_size, ram_off;
  uint8_t*  cpu[HVF_MAX_CPUS];
  size_t    ncpu[HVF_MAX_CPUS];
  uint8_t*  gic;
  size_t    ngic;
  uint32_t* words;
  uint64_t  nwords;
  char*     args;
  uint64_t  nargs;
} hvf_snap;

// Memory-safety limits on what the host reads from a snapshot, past every
// bound src/vmm/snapfile.bend decides (its largest part is 2^28 bytes of
// machine words; RAM is at most 2^40 bytes at an offset below 2^29).
#define HVF_SNAP_MAX_PART ((uint64_t)1 << 28)
#define HVF_SNAP_MAX_OFF  ((uint64_t)1 << 42)

static void hvf_restore_cpu(HvfCpu* c, int cpu) {
  if (hvf_snap.active && cpu >= 0 && cpu < HVF_MAX_CPUS && hvf_snap.cpu[cpu]) {
    hvf_load_regs(c, hvf_snap.cpu[cpu], hvf_snap.ncpu[cpu]);
    c->icc  = hvf_snap.cpu[cpu];
    c->nicc = hvf_snap.ncpu[cpu];
  }
}

// The saved GIC CPU registers (entries of kind 5), on the vCPU's thread.
static void hvf_restore_icc(HvfCpu* c) {
#ifdef __APPLE__
  const HvfRegEntry* e = (const HvfRegEntry*)c->icc;
  size_t             n = c->nicc / sizeof *e;
  for (size_t i = 0; hv.set_icc && i < n; i++) {
    if (e[i].key >> 16 == 5) {
      hv.set_icc(c->vcpu, (hv_gic_icc_reg_t)(e[i].key & 0xffff), e[i].val);
    }
  }
#endif
  c->icc  = NULL;
  c->nicc = 0;
}

// The gate before hv_vcpu_run.
static void hvf_gate(HvfCpu* c) {
  if (c->icc) {
    hvf_restore_icc(c);
  }
  int open = 0;
  if (atomic_compare_exchange_strong(&c->gate, &open, HVF_GATE_ACTIVE)) {
    return;
  }
  pthread_mutex_lock(&hvf_gate_mu);
  while (hvf_paused || c->saved_gen != hvf_save_gen) {
    pthread_mutex_unlock(&hvf_gate_mu);
    hvf_service(c);
    pthread_mutex_lock(&hvf_gate_mu);
    // A snapshot can arrive between service and retaking the gate.
    if (hvf_paused && c->saved_gen == hvf_save_gen) {
      pthread_cond_wait(&hvf_gate_cv, &hvf_gate_mu);
    }
  }
  uint64_t total = hvf_pause_total;
  atomic_store(&c->gate, HVF_GATE_ACTIVE);
  pthread_mutex_unlock(&hvf_gate_mu);
#ifdef __APPLE__
  if (total != c->pause_applied) {
    uint64_t off = 0;
    hv.get_vtimer_offset(c->vcpu, &off);
    hv.set_vtimer_offset(c->vcpu, off + (total - c->pause_applied));
    c->pause_applied = total;
  }
#else
  (void)total; // KVM's counter keeps running through a pause
#endif
}

static void hvf_ungate(HvfCpu* c) {
  // Preserve a pause or snapshot that raced this exit.
  atomic_fetch_and(&c->gate, ~HVF_GATE_ACTIVE);
}

#ifdef __APPLE__

// Runs the guest until an exit and encodes it as
// [kind, esr, far, ipa, x0, x1, x2, x3, xt] (each 64-bit value as hi, lo):
// kind 0 exception, 1 vtimer, 2 canceled, 3 + reason otherwise.
static void hvf_run(HvfCpu* c) {
  hvf_gate(c);
  hv_return_t r = hv.vcpu_run(c->vcpu);
  hvf_ungate(c);
  if (r != HV_SUCCESS) {
    c->out[c->nout++] = 1000 + (uint32_t)(r & 0xffff);
    return;
  }
  switch (c->exit->reason) {
    case HV_EXIT_REASON_EXCEPTION: {
      uint64_t esr = c->exit->exception.syndrome;
      c->out[c->nout++] = 0;
      hvf_put64(c, esr);
      hvf_put64(c, c->exit->exception.virtual_address);
      hvf_put64(c, c->exit->exception.physical_address);
      for (int i = 0; i < 4; i++) {
        hvf_put64(c, hvf_reg(c, (hv_reg_t)(HV_REG_X0 + i)));
      }
      // ISV set: the store's source register, so the pure side needs no
      // round trip to read it. SRT 31 is XZR.
      uint32_t srt = (uint32_t)(esr >> 16) & 31;
      int isv = (esr >> 24) & 1;
      hvf_put64(c, isv && srt != 31 ? hvf_reg(c, (hv_reg_t)(HV_REG_X0 + srt)) : 0);
      if (hvf_trace & 1) {
        fprintf(stderr, "[trace] esr=%08llx ipa=%09llx x0=%llx xt=%llx pc=%llx\n",
          (unsigned long long)esr, (unsigned long long)c->exit->exception.physical_address,
          (unsigned long long)hvf_reg(c, HV_REG_X0),
          (unsigned long long)(isv && srt != 31 ? hvf_reg(c, (hv_reg_t)(HV_REG_X0 + srt)) : 0),
          (unsigned long long)hvf_reg(c, HV_REG_PC));
      }
      break;
    }
    case HV_EXIT_REASON_VTIMER_ACTIVATED:
      c->out[c->nout++] = 1;
      break;
    case HV_EXIT_REASON_CANCELED:
      c->out[c->nout++] = 2;
      break;
    default:
      c->out[c->nout++] = 3 + (uint32_t)c->exit->reason;
      break;
  }
}

#elif defined(__aarch64__)

// KVM's exits as their facts, kind 2000 + KVM's exit reason:
// src/arm64/kvmexit.bend makes them Hypervisor.framework's (an MMIO exit a
// data abort, a forwarded PSCI call an HVC or SMC, a PSCI system event an HVC
// of SYSTEM_OFF or SYSTEM_RESET), so the machine sees one hypervisor. A
// signal is a cancel.
static void hvf_run(HvfCpu* c) {
  hvf_gate(c);
  c->in_mmio = 0;
  int r   = ioctl(c->fd, KVM_RUN, 0);
  int err = errno;
  hvf_ungate(c);
  c->run->immediate_exit = 0;
  if (r < 0) {
    if (hvf_trace & 1) {
      // the guest's EL1 state: ESR, ELR, FAR, SCTLR, TCR, TTBR0, MMFR0
      static const char* names[] = {"esr", "elr", "far", "sctlr", "tcr", "ttbr0", "mmfr0"};
      uint64_t           ids[7]  = {ARM64_SYS_REG(3, 0, 5, 2, 0), ARM64_SYS_REG(3, 0, 4, 0, 1),
                  ARM64_SYS_REG(3, 0, 6, 0, 0), ARM64_SYS_REG(3, 0, 1, 0, 0), ARM64_SYS_REG(3, 0, 2, 0, 2),
                  ARM64_SYS_REG(3, 0, 2, 0, 0), ARM64_SYS_REG(3, 0, 0, 7, 0)};
      fprintf(stderr, "[trace] kvm_run: %s, pc=%llx lr=%llx", strerror(err), (unsigned long long)vmb_get(c, 31),
        (unsigned long long)vmb_get(c, 30));
      for (int i = 0; i < 7; i++) {
        uint64_t           v   = 0;
        struct kvm_one_reg one = {ids[i], (uint64_t)(uintptr_t)&v};
        ioctl(c->fd, KVM_GET_ONE_REG, &one);
        fprintf(stderr, " %s=%llx", names[i], (unsigned long long)v);
      }
      fprintf(stderr, "\n");
    }
    c->out[c->nout++] = err == EINTR || err == EAGAIN ? 2 : 1000 + (uint32_t)err;
    return;
  }
  switch (c->run->exit_reason) {
    case KVM_EXIT_MMIO: {
      // src/arm64/kvmexit.bend makes it a data abort
      uint32_t len = c->run->mmio.len;
      uint64_t xt  = 0, a = c->run->mmio.phys_addr;
      if (c->run->mmio.is_write) {
        memcpy(&xt, c->run->mmio.data, len <= 8 ? len : 8);
      }
      c->in_mmio        = 1;
      c->out[c->nout++] = 2000 + KVM_EXIT_MMIO;
      c->out[c->nout++] = len;
      c->out[c->nout++] = c->run->mmio.is_write ? 1 : 0;
      hvf_put64(c, a);
      hvf_put64(c, xt);
      break;
    }
    case KVM_EXIT_HYPERCALL: {
      // an HVC or SMC (src/arm64/kvmexit.bend)
      int smc = 0;
#ifdef KVM_HYPERCALL_EXIT_SMC
      smc = (c->run->hypercall.flags & KVM_HYPERCALL_EXIT_SMC) != 0;
#endif
      c->out[c->nout++] = 2000 + KVM_EXIT_HYPERCALL;
      c->out[c->nout++] = (uint32_t)smc;
      for (int i = 0; i < 4; i++) {
        hvf_put64(c, vmb_get(c, (uint64_t)i));
      }
      break;
    }
    case KVM_EXIT_SYSTEM_EVENT:
      // SYSTEM_RESET or SYSTEM_OFF (src/arm64/kvmexit.bend)
      c->out[c->nout++] = 2000 + KVM_EXIT_SYSTEM_EVENT;
      c->out[c->nout++] = c->run->system_event.type;
      break;
    case KVM_EXIT_INTR:
      c->out[c->nout++] = 2;
      break;
    default:
      c->out[c->nout++] = 3 + c->run->exit_reason;
      break;
  }
}

#else

// KVM's x86 exits as their facts, kind 2000 + KVM's exit reason
// (src/x86/xexit.bend decodes them):
//   MMIO       [2006, length, is a write, address (hi, lo), value (hi, lo)]
//   port IO    [2002, is an OUT, size, port, count, the first value]
//   shutdown   [2008] (a triple fault)
// A signal is a cancel (2).
static void hvf_run(HvfCpu* c) {
  hvf_gate(c);
  c->in_mmio = 0;
  c->in_io   = 0;
  int r   = ioctl(c->fd, KVM_RUN, 0);
  int err = errno;
  hvf_ungate(c);
  c->run->immediate_exit = 0;
  if (r < 0) {
    if (hvf_trace & 1) {
      // where the vCPU was (a kick: pause, a snapshot)
      struct kvm_regs     regs;
      struct kvm_sregs    sr;
      struct kvm_mp_state mp = {0};
      ioctl(c->fd, KVM_GET_REGS, &regs);
      ioctl(c->fd, KVM_GET_SREGS, &sr);
      ioctl(c->fd, KVM_GET_MP_STATE, &mp);
      fprintf(stderr, "[trace] kvm_run: %s, rip=%llx cs=%x/%llx cr0=%llx rflags=%llx efer=%llx mp=%u\n", strerror(err),
              (unsigned long long)regs.rip, sr.cs.selector, (unsigned long long)sr.cs.base, (unsigned long long)sr.cr0,
              (unsigned long long)regs.rflags, (unsigned long long)sr.efer, mp.mp_state);
    }
    c->out[c->nout++] = err == EINTR || err == EAGAIN ? 2 : 1000 + (uint32_t)err;
    return;
  }
  switch (c->run->exit_reason) {
    case KVM_EXIT_MMIO: {
      uint32_t len = c->run->mmio.len;
      uint64_t xt  = 0, a = c->run->mmio.phys_addr;
      if (c->run->mmio.is_write) {
        memcpy(&xt, c->run->mmio.data, len <= 8 ? len : 8);
      }
      c->in_mmio        = 1;
      c->out[c->nout++] = 2000 + KVM_EXIT_MMIO;
      c->out[c->nout++] = len;
      c->out[c->nout++] = c->run->mmio.is_write ? 1 : 0;
      hvf_put64(c, a);
      hvf_put64(c, xt);
      break;
    }
    case KVM_EXIT_IO: {
      uint32_t       size = c->run->io.size, v = 0;
      const uint8_t* d    = (const uint8_t*)c->run + c->run->io.data_offset;
      int            out  = c->run->io.direction == KVM_EXIT_IO_OUT;
      if (out) {
        memcpy(&v, d, size <= 4 ? size : 4);
      } else {
        c->in_io = 1;
      }
      if (hvf_trace & 1) {
        fprintf(stderr, "[trace] io %s port=%x size=%u count=%u v=%x\n", out ? "out" : "in", c->run->io.port, size,
                c->run->io.count, v);
      }
      c->out[c->nout++] = 2000 + KVM_EXIT_IO;
      c->out[c->nout++] = (uint32_t)out;
      c->out[c->nout++] = size;
      c->out[c->nout++] = c->run->io.port;
      c->out[c->nout++] = c->run->io.count;
      c->out[c->nout++] = v;
      break;
    }
    case KVM_EXIT_SHUTDOWN:
      c->out[c->nout++] = 2000 + KVM_EXIT_SHUTDOWN;
      break;
    case KVM_EXIT_INTR:
      c->out[c->nout++] = 2;
      break;
    default:
      if (hvf_trace & 1) {
        fprintf(stderr, "[trace] kvm exit %u\n", c->run->exit_reason);
      }
      c->out[c->nout++] = 3 + c->run->exit_reason;
      break;
  }
}

#endif

static void hvf_do(HvfCpu* c, int cpu) {
  c->nout = 0;
  pthread_mutex_lock(&c->mu);
  HvfQueued q[HVF_QUEUE];
  int       n = c->nqueue;
  memcpy(q, c->queue, sizeof(HvfQueued) * (size_t)n);
  c->nqueue = 0;
  pthread_mutex_unlock(&c->mu);
  for (int i = 0; i < n; i++) {
    hvf_apply(c, &q[i]);
  }
  switch (c->op) {
    case OP_CREATE: {
      if (c->created) {
        c->out[c->nout++] = 0;
        break;
      }
      int r = vmb_vcpu_create(c, cpu);
      if (r == 0) {
        pthread_mutex_lock(&hvf_gate_mu);
        c->created = 1;
        c->saved_gen = hvf_save_gen;
        pthread_mutex_unlock(&hvf_gate_mu);
        hvf_restore_cpu(c, cpu);
      }
      c->out[c->nout++] = (uint32_t)r;
      break;
    }
    case OP_RUN: {
      hvf_run(c);
      _Atomic uint32_t* n = &c->exits[hvf_exit_bucket(c->out)];
      atomic_store_explicit(n, atomic_load_explicit(n, memory_order_relaxed) + 1, memory_order_relaxed);
      break;
    }
    case OP_SET_REG:
      // a: our register number (0..30 Xn, 31 PC, 32 CPSR), b: value
      c->out[c->nout++] = vmb_set(c, c->a, c->b) == 0 ? 0 : HVF_ERR;
      break;
    case OP_GET_REG:
      hvf_put64(c, vmb_get(c, c->a));
      break;
    case OP_SET_VTIMER_MASK:
      c->out[c->nout++] = vmb_vtimer_mask(c, c->a != 0) == 0 ? 0 : HVF_ERR;
      break;
  }
}

// The handoff between the Bend event loop and a vCPU thread spins briefly
// before it sleeps: an MMIO exit usually comes back within microseconds, and
// a futex or pipe round trip costs more than that.
#define HVF_SPIN_NS 40000

static inline void hvf_relax(void) {
#if defined(__x86_64__)
  __asm__ volatile("pause");
#else
  __asm__ volatile("yield");
#endif
}

static uint64_t hvf_ns(void) {
#ifdef __APPLE__
  static mach_timebase_info_data_t tb;
  if (!tb.denom) {
    mach_timebase_info(&tb);
  }
  return mach_absolute_time() * tb.numer / tb.denom;
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}

static void* hvf_thread(void* arg) {
  int     cpu = (int)(intptr_t)arg;
  HvfCpu* c   = &hvf_cpus[cpu];
  int spin = 1;
  for (;;) {
    uint64_t until = spin ? hvf_ns() + HVF_SPIN_NS : 0;
    while (atomic_load(&c->state) != 1) {
      if (spin && hvf_ns() < until) {
        hvf_relax();
        continue;
      }
      // Requests publish state before checking sleeping. Snapshot
      // notifications persist under mu even if they precede the wait.
      pthread_mutex_lock(&c->mu);
      atomic_store(&c->sleeping, 1);
      while (atomic_load(&c->state) != 1 && !c->save_pending) {
        pthread_cond_wait(&c->cv, &c->mu);
      }
      atomic_store(&c->sleeping, 0);
      int save = c->save_pending;
      c->save_pending = 0;
      pthread_mutex_unlock(&c->mu);
      if (save) {
        hvf_service(c);
      }
    }
    hvf_do(c, cpu);
    atomic_store(&c->state, 2);
    // A parked event loop needs a pipe wakeup. Skip the worker's
    // spin while the OS schedules the reader.
    spin = !atomic_load(&c->parked);
    if (!spin) {
      char b = 1;
      (void)!write(c->pipe[1], &b, 1);
    }
  }
  return NULL;
}

// Effects
// =======

// Hvf.init(ram_mb, gicd_hi, gicd_lo, gicr_hi, gicr_lo, ram_hi, ram_lo, cpus)
// -> U32: creates the VM, its GICv3 and RAM. 0 on success, else a step code.
Term hvf_init_run(Env e, Term* f, IoWork* w) {
  if (vmb_open() != 0) {
    return (Term)1;
  }
  hvf_trace = getenv("BEND_VMM_TRACE") ? atoi(getenv("BEND_VMM_TRACE")) : 0;
  if ((u32)f[7] == 0 || (u32)f[7] > HVF_MAX_CPUS) {
    return (Term)6; // 1 to 64 vCPUs
  }
  int rc = vmb_create(hvf_u64(f[1], f[2]), hvf_u64(f[3], f[4]), (u32)f[7]);
  if (rc != 0) {
    return (Term)(u32)rc;
  }
  hvf_ram_size = (uint64_t)(u32)f[0] << 20;
  hvf_ram_base = hvf_u64(f[5], f[6]);
  if (hvf_snap.active) {
    // a restore: guest RAM is the snapshot's, copy-on-write from the file
    hvf_ram_size = hvf_snap.ram_size;
    hvf_ram_base = hvf_snap.ram_base;
    hvf_ram = mmap(NULL, hvf_ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, hvf_snap.fd, (off_t)hvf_snap.ram_off);
    hvf_base_fd      = hvf_snap.fd;
    hvf_base_off     = hvf_snap.ram_off;
    hvf_base_private = 0;
  } else {
    hvf_ram = mmap(NULL, hvf_ram_size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  }
  if (hvf_ram == MAP_FAILED) {
    return (Term)4;
  }
  if (vmb_map(hvf_ram, hvf_ram_base, hvf_ram_size, VMB_R | VMB_W | VMB_X) != 0) {
    return (Term)5;
  }
#ifdef __APPLE__
  hvf_hw = calloc(((hvf_ram_size >> HVF_HW_SHIFT) + 63) / 64 + 1, sizeof *hvf_hw);
#endif
  return (Term)0;
}

static void hvf_tty_restore(void);

// zlib, opened on first use (a gzip-compressed kernel such as Ubuntu's
// vmlinuz). zlib.h clashes with names in Bend's generated C, so its stable
// z_stream ABI is declared here.
typedef struct {
  const uint8_t* next_in;
  unsigned       avail_in;
  unsigned long  total_in;
  uint8_t*       next_out;
  unsigned       avail_out;
  unsigned long  total_out;
  const char*    msg;
  void*          state;
  void*          zalloc;
  void*          zfree;
  void*          opaque;
  int            data_type;
  unsigned long  adler;
  unsigned long  reserved;
} hvf_zstream;

#define HVF_Z_OK         0
#define HVF_Z_STREAM_END 1
#define HVF_Z_NO_FLUSH   0

static struct {
  void* lib;
  int (*init2)(hvf_zstream*, int, const char*, int);
  int (*inflate)(hvf_zstream*, int);
  int (*end)(hvf_zstream*);
} hvf_z;

// Inflates n bytes at src into dst (room bytes): a gzip file (bits 31) or a
// raw deflate stream (bits -12, as qcow2's compressed clusters). The output
// size, or -1 (room filling up is no error for a raw stream).
static int64_t hvf_inflate(const uint8_t* src, uint64_t n, uint8_t* dst, uint64_t room, int bits) {
  if (!hvf_z.lib) {
#ifdef __APPLE__
    hvf_z.lib = dlopen("/usr/lib/libz.1.dylib", RTLD_NOW);
#else
    hvf_z.lib = dlopen("libz.so.1", RTLD_NOW);
#endif
    if (!hvf_z.lib) {
      return -1;
    }
    hvf_z.init2   = dlsym(hvf_z.lib, "inflateInit2_");
    hvf_z.inflate = dlsym(hvf_z.lib, "inflate");
    hvf_z.end     = dlsym(hvf_z.lib, "inflateEnd");
  }
  hvf_zstream z = {0};
  z.next_in  = src;
  z.avail_in = (unsigned)n;
  if (!hvf_z.init2 || hvf_z.init2(&z, bits, "1.2.12", (int)sizeof z) != HVF_Z_OK) {
    return -1;
  }
  uint64_t out = 0;
  int      r   = HVF_Z_OK;
  while (r == HVF_Z_OK && out < room) {
    uint64_t chunk = room - out > 0x40000000 ? 0x40000000 : room - out;
    z.next_out  = dst + out;
    z.avail_out = (unsigned)chunk;
    r = hvf_z.inflate(&z, HVF_Z_NO_FLUSH);
    out += chunk - z.avail_out;
  }
  hvf_z.end(&z);
  return r == HVF_Z_STREAM_END || (bits < 0 && out > 0) ? (int64_t)out : -1;
}

static int64_t hvf_gunzip(uint8_t* src, uint64_t n, uint8_t* dst, uint64_t room) {
  // windowBits 15 + 16: a gzip wrapper
  return hvf_inflate(src, n, dst, room, 31);
}

// A single XZ stream. Limit decoder workspace separately from the output
// in guest RAM. Resolve the stable liblzma ABI only for an XZ kernel.
static int64_t hvf_unxz(const uint8_t* src, size_t n, uint8_t* dst, size_t room) {
#ifdef __APPLE__
  void* lib = dlopen("/usr/lib/liblzma.5.dylib", RTLD_NOW | RTLD_LOCAL);
#else
  void* lib = dlopen("liblzma.so.5", RTLD_NOW | RTLD_LOCAL);
#endif
  if (!lib) return -1;
  int (*decode)(uint64_t*, uint32_t, const void*, const uint8_t*, size_t*,
                size_t, uint8_t*, size_t*, size_t) = dlsym(lib, "lzma_stream_buffer_decode");
  uint64_t limit = 32u << 20;
  size_t in = 0, out = 0;
  int ok = decode && decode(&limit, 0, NULL, src, &in, n, dst, &out, room) == 0;
  dlclose(lib);
  return ok && in == n && out > 0 && out <= INT64_MAX ? (int64_t)out : -1;
}

// Hvf.load(path, gpa_hi, gpa_lo, codec, off, len) -> U32: copies a file into
// RAM, decoding as directed by Image.codec (0 raw, 1 gzip, 2 XZ) or
// Image.zboot (gzip). With nonzero len, load only len bytes from off (an EFI zboot
// image's payload). The size in RAM, or 0xFFFFFFFF.
Term hvf_load_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  int   fd   = open(path, O_RDONLY);
  free(path);
  if (fd < 0) {
    return (Term)HVF_ERR;
  }
  struct stat st;
  if (fstat(fd, &st) != 0) {
    close(fd);
    return (Term)HVF_ERR;
  }
  uint8_t* file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (file == MAP_FAILED) {
    return (Term)HVF_ERR;
  }
  uint64_t gpa = hvf_u64(f[1], f[2]);
  int64_t  got = -1;
  uint64_t off = (u32)f[5] != 0 ? (u32)f[4] : 0;
  uint64_t len = (u32)f[5] != 0 ? (u32)f[5] : (uint64_t)st.st_size;
  if (off > (uint64_t)st.st_size || len > (uint64_t)st.st_size - off) {
    munmap(file, (size_t)st.st_size);
    return (Term)HVF_ERR;
  }
  if ((u32)f[3] != 0) {
    uint8_t* dst = hvf_ptr(gpa, 1);
    if (dst) {
      size_t room = hvf_ram_size - (gpa - hvf_ram_base);
      if ((u32)f[3] == 1) got = hvf_gunzip(file + off, len, dst, room);
      if ((u32)f[3] == 2) got = hvf_unxz(file + off, len, dst, room);
      hvf_wrote(dst, got > 0 ? (uint64_t)got : 0);
    }
  } else {
    uint8_t* dst = hvf_ptr(gpa, len);
    if (dst) {
      memcpy(dst, file + off, (size_t)len);
      hvf_wrote(dst, len);
      got = (int64_t)len;
    }
  }
  munmap(file, (size_t)st.st_size);
  return (Term)(got >= 0 && got < HVF_ERR ? (u32)got : HVF_ERR);
}

// This program's arguments, NUL-separated, as the Bend side gave them
// (Hvf.set_args): for snapshots and the restart after a reset, with no need
// of /proc (absent in some chroots and containers).
static char*    hvf_argbuf;
static uint64_t hvf_arglen;

// Hvf.set_args(bytes) -> U32: the arguments, each followed by a 0 byte.
// Hvf.set_prog(n) -> U32: the first n arguments start the VMM (["bend-vmm"],
// or a caller's ["vk8s", "vmm"], Vmm.run); Hvf.prog answers it, so a
// restore knows where the saved options begin.
static uint32_t hvf_prog = 1;

Term hvf_set_prog_run(Env e, Term* f, IoWork* w) {
  hvf_prog = (u32)f[0];
  return (Term)0;
}

Term hvf_prog_run(Env e, Term* f, IoWork* w) {
  return (Term)hvf_prog;
}

Term hvf_set_args_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* b = io_cbuf(e, f[0], &n, CID(Con));
  free(hvf_argbuf);
  hvf_argbuf = b;
  hvf_arglen = b ? n : 0;
  return (Term)0;
}

// Hvf.exe_path() -> String: this executable as the system names it
// (_NSGetExecutablePath, /proc/self/exe), or "" when it cannot. Bend picks
// what a reset runs (Files.exec_path).
Term hvf_exe_path_run(Env e, Term* f, IoWork* w) {
  char path[4096] = "";
#ifdef __APPLE__
  uint32_t size = sizeof path;
  if (_NSGetExecutablePath(path, &size) != 0) {
    path[0] = 0;
  }
#else
  ssize_t pl = readlink("/proc/self/exe", path, sizeof path - 1);
  path[pl > 0 ? pl : 0] = 0; // readlink does not end the string
#endif
  return io_str(e, path, strlen(path));
}

// What a reset runs (Hvf.set_exec: Bend picks it, Files.exec_path).
static char* hvf_exec;

static void hvf_reexec_release(void);

// Hvf.set_exec(path) -> U32: the program Hvf.reexec runs. 0.
Term hvf_set_exec_run(Env e, Term* f, IoWork* w) {
  u64 n;
  free(hvf_exec);
  hvf_exec = io_cstr(e, f[0], &n);
  return (Term)0;
}

// Hvf.reexec() -> U32: restarts this program (Hvf.set_exec) with its
// original arguments (PSCI SYSTEM_RESET: a fresh VM is the simplest correct
// reset); the terminal is restored and stdout flushed first. Answers only
// when it cannot (an errno).
Term hvf_reexec_run(Env e, Term* f, IoWork* w) {
  hvf_tty_restore();
  fflush(stdout);
  char* argv[1024];
  int   argc = 0;
  for (uint64_t at = 0; at < hvf_arglen && argc < 1023; at += strlen(hvf_argbuf + at) + 1) {
    argv[argc++] = hvf_argbuf + at;
  }
  argv[argc] = NULL;
  int ok = argc > 0 && hvf_exec && hvf_exec[0];
  if (ok) {
    hvf_reexec_release();
    execv(hvf_exec, argv);
  }
  int err = ok ? errno : ENOENT;
  fprintf(stderr, "bend-vmm: cannot re-execute %s: %s\n", hvf_exec ? hvf_exec : "", strerror(err));
  return (Term)(u32)err;
}

// Hvf.file_size(path) -> U32: a file's size, or 0xFFFFFFFF (also past 4 GiB).
Term hvf_file_size_run(Env e, Term* f, IoWork* w) {
  u64         n;
  char*       path = io_cstr(e, f[0], &n);
  struct stat st;
  int         ok = stat(path, &st) == 0 && st.st_size < HVF_ERR;
  free(path);
  return (Term)(ok ? (u32)st.st_size : HVF_ERR);
}

// Guest RAM is shared with vCPUs on other cores, and arm64 may make two
// stores (a used element, then the used idx) or two loads (the avail idx,
// then the ring slot it announces) visible out of order. A full fence
// before every Hvf.read and Hvf.write orders each guest-memory access
// after everything the VMM did before it, as virtio asks of a device (the
// Linux driver's virtio_rmb/virtio_wmb on the other side).
static inline void hvf_guest_fence(void) {
  atomic_thread_fence(memory_order_seq_cst);
}

// Hvf.write(gpa_hi, gpa_lo, bytes) -> U32: 0, or 0xFFFFFFFF outside RAM.
Term hvf_write_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* buf = io_cbuf(e, f[2], &n, CID(Con));
  if (buf == NULL) {
    return (Term)HVF_ERR;
  }
  uint8_t* dst = hvf_ptr(hvf_u64(f[0], f[1]), n);
  if (dst) {
    hvf_guest_fence();
    memcpy(dst, buf, n);
    hvf_wrote(dst, n);
  }
  free(buf);
  return (Term)(dst ? 0 : HVF_ERR);
}

// Hvf.read(gpa_hi, gpa_lo, len) -> List<U32>: the bytes, or [] outside RAM.
Term hvf_read_run(Env e, Term* f, IoWork* w) {
  u64      n   = (u32)f[2];
  uint8_t* src = hvf_ptr(hvf_u64(f[0], f[1]), n);
  if (src) {
    hvf_guest_fence();
  }
  return src ? io_list(e, (const char*)src, n) : term_pak(CID(Nil), 0);
}

static Term hvf_vcpu_more(Env e, IoWork* w) {
  HvfCpu* c = &hvf_cpus[w->hand];
  char    b[16];
  while (read(c->pipe[0], b, sizeof b) > 0) {
  }
  if (atomic_load(&c->state) != 2) {
    // a stale wakeup from an earlier answer taken by spinning
    return io_wait_on(w, c->pipe[0], POLLIN, 0, hvf_vcpu_more);
  }
  if (c->op == OP_RUN) {
    c->slow_run = hvf_ns() - c->posted_ns >= 5 * HVF_SPIN_NS;
  }
  atomic_store(&c->parked, 0);
  atomic_store(&c->state, 0);
  return hvf_words(e, c->out, c->nout);
}

// Hvf.vcpu(cpu, op, a_hi, a_lo, b_hi, b_lo) -> List<U32>: runs one request
// on the vCPU's thread (creating the thread on OP_CREATE).
Term hvf_vcpu_run(Env e, Term* f, IoWork* w) {
  u32 cpu = (u32)f[0];
  if (cpu >= HVF_MAX_CPUS) {
    uint32_t err = HVF_ERR;
    return hvf_words(e, &err, 1);
  }
  HvfCpu* c = &hvf_cpus[cpu];
  if (!c->live) {
    if (pipe(c->pipe) != 0) {
      uint32_t err = HVF_ERR;
      return hvf_words(e, &err, 1);
    }
    fcntl(c->pipe[0], F_SETFL, O_NONBLOCK);
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->cv, NULL);
    c->live = 1;
    pthread_create(&c->thread, NULL, hvf_thread, (void*)(intptr_t)cpu);
  }
  c->op = (int)(u32)f[1];
  c->a  = hvf_u64(f[2], f[3]);
  c->b  = hvf_u64(f[4], f[5]);
  atomic_store(&c->state, 1);
  if (atomic_load(&c->sleeping)) {
    pthread_mutex_lock(&c->mu);
    pthread_cond_signal(&c->cv);
    pthread_mutex_unlock(&c->mu);
  }
  // A guest spending hundreds of microseconds in OP_RUN is unlikely
  // to return during a spin. Park immediately after a long run. A quick
  // answer restores spinning for the next MMIO burst. Register operations
  // always use the fast path and do not change the run history.
  c->posted_ns = hvf_ns();
  uint64_t until = c->posted_ns + HVF_SPIN_NS;
  if (c->op == OP_RUN && c->slow_run) {
    until = c->posted_ns;
    c->slow_run = 0;
  }
  while (hvf_ns() < until) {
    if (atomic_load(&c->state) == 2) {
      atomic_store(&c->state, 0);
      return hvf_words(e, c->out, c->nout);
    }
    hvf_relax();
  }
  atomic_store(&c->parked, 1);
  if (atomic_load(&c->state) == 2) {
    atomic_store(&c->parked, 0);
    atomic_store(&c->state, 0);
    return hvf_words(e, c->out, c->nout);
  }
  w->hand = (intptr_t)cpu;
  return io_wait_on(w, c->pipe[0], POLLIN, 0, hvf_vcpu_more);
}

// Hvf.vcpu_queue(cpu, op, reg, hi, lo) -> U32: queues a register write
// (OP_SET_REG) or a PC advance (OP_ADVANCE_PC) for the vCPU's next request;
// answers at once. A full queue waits for the vCPU thread to drain it.
Term hvf_vcpu_queue_run(Env e, Term* f, IoWork* w) {
  u32 cpu = (u32)f[0];
  if (cpu >= HVF_MAX_CPUS || !hvf_cpus[cpu].live) {
    return (Term)HVF_ERR;
  }
  HvfCpu* c = &hvf_cpus[cpu];
  for (;;) {
    pthread_mutex_lock(&c->mu);
    if (c->nqueue < HVF_QUEUE) {
      c->queue[c->nqueue++] = (HvfQueued){(int)(u32)f[1], (u32)f[2], hvf_u64(f[3], f[4])};
      pthread_mutex_unlock(&c->mu);
      return (Term)0;
    }
    pthread_mutex_unlock(&c->mu);
    sched_yield();
  }
}

// Hvf.x86_pio_put(words) -> U32: the x86 port machine's state as Bend
// encodes it (Pio.saved), kept for the next snapshot (X86.vm_plan's kind
// 25). Hvf.x86_pio_get() -> List<U32>: those words, or what a restore read.
Term hvf_x86_pio_put_run(Env e, Term* f, IoWork* w) {
#if defined(__x86_64__) && !defined(__APPLE__)
  u64       n;
  uint32_t* ws = hvf_u32s(e, f[0], &n);
  free(kvm_pio);
  kvm_pio  = ws;
  kvm_npio = n;
  return (Term)0;
#else
  (void)e;
  (void)f;
  return (Term)HVF_ERR;
#endif
}

Term hvf_x86_pio_get_run(Env e, Term* f, IoWork* w) {
#if defined(__x86_64__) && !defined(__APPLE__)
  return hvf_words(e, kvm_pio, kvm_pio ? kvm_npio : 0);
#else
  return term_pak(CID(Nil), 0);
#endif
}

// Hvf.arch() -> U32: the guest architecture this host runs: 0 arm64
// (Hypervisor.framework, KVM on arm64), 1 x86_64 (KVM on x86_64).
Term hvf_arch_run(Env e, Term* f, IoWork* w) {
#if defined(__x86_64__) && !defined(__APPLE__)
  return (Term)1;
#else
  return (Term)0;
#endif
}

// Hvf.x86_setup(gsis, cpuid, words, pics) -> U32: before Hvf.init on an
// x86_64 host, the machine's interrupt numbers as IOAPIC pins (X86.gsi_table: one
// byte per INTID, 255 none), the CPUID rules (Boot.cpuid_rules: five words
// each) and the rest of the machine (X86.kvm_words: RAM's low end and high
// base (hi, lo each), the identity map's and the TSS's addresses, LINT0's
// and LINT1's delivery modes, the PIT's flags) and the PICs (X86.pic_words:
// each one's vector base and mask). 0, or 0xFFFFFFFF elsewhere or for a
// malformed list.
Term hvf_x86_setup_run(Env e, Term* f, IoWork* w) {
#if defined(__x86_64__) && !defined(__APPLE__)
  u64       ng, nr, nk;
  uint32_t* g = hvf_u32s(e, f[0], &ng);
  uint32_t* r = hvf_u32s(e, f[1], &nr);
  uint32_t* k = hvf_u32s(e, f[2], &nk);
  u64       np;
  uint32_t* pw = hvf_u32s(e, f[3], &np);
  if (ng > sizeof kvm_gsi || nr % 5 != 0 || nk != 9 || np != 4) {
    free(g);
    free(r);
    free(k);
    free(pw);
    return (Term)HVF_ERR;
  }
  for (int i = 0; i < 4; i++) {
    kvm_pics[i] = pw[i];
  }
  free(pw);
  hvf_x86_low_max = ((uint64_t)k[0] << 32) | k[1];
  hvf_x86_high    = ((uint64_t)k[2] << 32) | k[3];
  kvm_idmap       = k[4];
  kvm_tss         = k[5];
  kvm_lint0       = k[6];
  kvm_lint1       = k[7];
  kvm_pit_flags   = k[8];
  free(k);
  memset(kvm_gsi, 255, sizeof kvm_gsi);
  for (u64 i = 0; i < ng; i++) {
    kvm_gsi[i] = g[i] < 24 ? (uint8_t)g[i] : 255;
  }
  kvm_gsi_set = 1;
  free(g);
  free(kvm_cpuid_rules);
  kvm_cpuid_rules  = r;
  kvm_ncpuid_rules = nr;
  return (Term)0;
#else
  (void)e;
  (void)f;
  return (Term)HVF_ERR;
#endif
}

// Hvf.x86_boot(cpu, words) -> U32: an x86_64 vCPU's registers before its
// first run, as Boot.regs (src/x86/boot.bend) lays them out: rip, rsi,
// rsp, rflags, cr0, cr3, cr4, efer (hi, lo each), the GDT's base (hi, lo)
// and limit, the IDT's, then cs, ds, es, fs, gs, ss, tr, ldt as base (hi,
// lo), limit, selector, type, present, dpl, db, s, l, g, avl, unusable.
// 0, or 0xFFFFFFFF.
Term hvf_x86_boot_run(Env e, Term* f, IoWork* w) {
#if defined(__x86_64__) && !defined(__APPLE__)
  u32       cpu = (u32)f[0];
  u64       n;
  uint32_t* ws = hvf_u32s(e, f[1], &n);
  if (cpu >= kvm_ncpus || n != 126) {
    free(ws);
    return (Term)HVF_ERR;
  }
  HvfCpu*          c = &hvf_cpus[cpu];
  struct kvm_regs  regs;
  struct kvm_sregs sregs;
  memset(&regs, 0, sizeof regs);
  if (ioctl(c->fd, KVM_GET_SREGS, &sregs) != 0) {
    free(ws);
    return (Term)HVF_ERR;
  }
#define HVF_W64(i) (((uint64_t)ws[i] << 32) | ws[(i) + 1])
  regs.rip         = HVF_W64(0);
  regs.rsi         = HVF_W64(2);
  regs.rsp         = HVF_W64(4);
  regs.rflags      = HVF_W64(6);
  sregs.cr0        = HVF_W64(8);
  sregs.cr3        = HVF_W64(10);
  sregs.cr4        = HVF_W64(12);
  sregs.efer       = HVF_W64(14);
  sregs.gdt.base   = HVF_W64(16);
  sregs.gdt.limit  = (uint16_t)ws[18];
  sregs.idt.base   = HVF_W64(19);
  sregs.idt.limit  = (uint16_t)ws[21];
  struct kvm_segment* segs[8] = {&sregs.cs, &sregs.ds, &sregs.es, &sregs.fs, &sregs.gs, &sregs.ss, &sregs.tr, &sregs.ldt};
  for (int i = 0; i < 8; i++) {
    const uint32_t*     s = ws + 22 + 13 * i;
    struct kvm_segment* g = segs[i];
    g->base               = ((uint64_t)s[0] << 32) | s[1];
    g->limit              = s[2];
    g->selector           = (uint16_t)s[3];
    g->type               = (uint8_t)s[4];
    g->present            = (uint8_t)s[5];
    g->dpl                = (uint8_t)s[6];
    g->db                 = (uint8_t)s[7];
    g->s                  = (uint8_t)s[8];
    g->l                  = (uint8_t)s[9];
    g->g                  = (uint8_t)s[10];
    g->avl                = (uint8_t)s[11];
    g->unusable           = (uint8_t)s[12];
  }
#undef HVF_W64
  free(ws);
  if (ioctl(c->fd, KVM_SET_SREGS, &sregs) != 0 || ioctl(c->fd, KVM_SET_REGS, &regs) != 0) {
    return (Term)HVF_ERR;
  }
  return (Term)0;
#else
  (void)e;
  (void)f;
  return (Term)HVF_ERR;
#endif
}

// Hvf.gic_route(reg, hi, lo) -> U32: writes the vGIC distributor register
// at offset reg (src/arm64/irqroute.bend: an SPI's GICD_IROUTER before it is
// raised). 0, or HVF_ERR where the hypervisor cannot (KVM).
Term hvf_gic_route_run(Env e, Term* f, IoWork* w) {
  int r = vmb_dist_write((u32)f[0], hvf_u64(f[1], f[2]));
  if (hvf_trace & 2) {
    fprintf(stderr, "[trace] gic %#x <- %#llx (%d)\n", (u32)f[0], (unsigned long long)hvf_u64(f[1], f[2]), r);
  }
  return (Term)(r == 0 ? 0 : HVF_ERR);
}

// Hvf.irq(intid, level) -> U32: sets an SPI's level (0 low, else high).
Term hvf_irq_run(Env e, Term* f, IoWork* w) {
  int r = vmb_spi((u32)f[0], (u32)f[1] != 0);
  if (hvf_trace & 2) {
    fprintf(stderr, "[trace] irq %u -> %u (%d)\n", (u32)f[0], (u32)f[1], r);
  }
  return (Term)(r == 0 ? 0 : HVF_ERR);
}

// Console and disks
// =================

// Console output is buffered and written by a flusher thread within
// hvf_con.us (Out.batch_us), so a guest printing byte by byte costs no
// syscall per byte; past hvf_con.max waiting (Out.backlog) it is dropped.
// src/dev/conlog.bend decides both (Hvf.out_limits).
// (one struct on cache lines of its own: the event loop and the flusher
// thread share it, and no other global may share its lines; Apple's lines
// are 128 bytes)
static struct {
  pthread_mutex_t mu;
  pthread_cond_t  cv;
  size_t          max;
  useconds_t      us;
  char*           buf;
  size_t          n, cap;
  int             started;
} hvf_con __attribute__((aligned(128))) = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, (size_t)16 << 20, 1000, NULL, 0, 0, 0};

// Serializes writers, so the flush at exit waits for one in flight.
static pthread_mutex_t hvf_out_wmu __attribute__((aligned(128))) = PTHREAD_MUTEX_INITIALIZER;

static void hvf_out_flush(void) {
  pthread_mutex_lock(&hvf_out_wmu);
  pthread_mutex_lock(&hvf_con.mu);
  char*  buf = hvf_con.buf;
  size_t n   = hvf_con.n;
  hvf_con.buf = NULL;
  hvf_con.n = hvf_con.cap = 0;
  pthread_mutex_unlock(&hvf_con.mu);
  // stdout may be non-blocking (the runtime's IO loop) and a slow pipe
  // reader fills it: wait until it drains rather than drop output.
  for (size_t at = 0; at < n;) {
    ssize_t k = write(1, buf + at, n - at);
    if (k < 0 && (errno == EAGAIN || errno == EINTR)) {
      struct pollfd p = {1, POLLOUT, 0};
      poll(&p, 1, 100);
      continue;
    }
    if (k <= 0) {
      break;
    }
    at += (size_t)k;
  }
  free(buf);
  pthread_mutex_unlock(&hvf_out_wmu);
}

static void* hvf_out_thread(void* arg) {
  for (;;) {
    pthread_mutex_lock(&hvf_con.mu);
    while (hvf_con.n == 0) {
      pthread_cond_wait(&hvf_con.cv, &hvf_con.mu);
    }
    pthread_mutex_unlock(&hvf_con.mu);
    usleep(hvf_con.us);
    hvf_out_flush();
  }
  return NULL;
}

// Hvf.out(bytes) -> U32: queues raw bytes for stdout (guest console output
// is bytes, not text: IO.write would re-encode them as UTF-8).
Term hvf_out_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* buf = io_cbuf(e, f[0], &n, CID(Con));
  if (buf == NULL) {
    return (Term)HVF_ERR;
  }
  pthread_mutex_lock(&hvf_con.mu);
  if (!hvf_con.started) {
    pthread_t t;
    hvf_con.started = 1;
    pthread_create(&t, NULL, hvf_out_thread, NULL);
    atexit(hvf_out_flush);
  }
  // nobody draining stdout (a stalled pipe) must not grow the VMM without
  // bound: past 16 MiB waiting, console output is dropped
  if (hvf_con.n + n > hvf_con.max) {
    n = 0;
  }
  if (hvf_con.n + n > hvf_con.cap) {
    hvf_con.cap = (hvf_con.n + n) * 2 + 4096;
    hvf_con.buf = io_mem(realloc(hvf_con.buf, hvf_con.cap));
  }
  if (n) {
    memcpy(hvf_con.buf + hvf_con.n, buf, n);
    hvf_con.n += n;
  }
  pthread_cond_signal(&hvf_con.cv);
  pthread_mutex_unlock(&hvf_con.mu);
  free(buf);
  return (Term)0;
}

// The VMM log gate's bucket (src/vmm/loggate.bend decides): kept here
// between messages, with the monotonic clock in ms.
static uint32_t hvf_lg[4] = {200000, 0, 0, 0};

// Hvf.log_state() -> List<U32>: [tokens, last ms (hi, lo), dropped, now ms
// (hi, lo)].
Term hvf_log_state_run(Env e, Term* f, IoWork* w) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t now   = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
  uint32_t ws[6] = {hvf_lg[0], hvf_lg[1], hvf_lg[2], hvf_lg[3], (uint32_t)(now >> 32), (uint32_t)now};
  return hvf_words(e, ws, 6);
}

// Hvf.log_put(tokens, last_hi, last_lo, dropped) -> U32: keeps the bucket. 0.
Term hvf_log_put_run(Env e, Term* f, IoWork* w) {
  for (int i = 0; i < 4; i++) {
    hvf_lg[i] = (u32)f[i];
  }
  return (Term)0;
}

// The texts of the once-a-run messages already printed (src/vmm/loggate.bend's
// Gate.once picks them); a reset re-executes, so the set lasts one VM run.
#define HVF_LOG_ONCE_MAX 256
static char*           hvf_lonce[HVF_LOG_ONCE_MAX];
static int             hvf_lonce_n;
static pthread_mutex_t hvf_lonce_mu = PTHREAD_MUTEX_INITIALIZER;

// Hvf.log_once(msg) -> U32: 1 the first time msg comes (it is kept), 0 after.
// Past HVF_LOG_ONCE_MAX texts every new one answers 1: printed, not kept.
Term hvf_log_once_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* msg   = io_cstr(e, f[0], &n);
  u32   first = 1;
  pthread_mutex_lock(&hvf_lonce_mu);
  for (int i = 0; i < hvf_lonce_n; i++) {
    if (strcmp(hvf_lonce[i], msg) == 0) {
      first = 0;
      break;
    }
  }
  if (first && hvf_lonce_n < HVF_LOG_ONCE_MAX) {
    hvf_lonce[hvf_lonce_n++] = msg;
    msg                      = NULL;
  }
  pthread_mutex_unlock(&hvf_lonce_mu);
  free(msg);
  return (Term)first;
}

// Hvf.out_flush() -> U32: writes the queued console output now, so a
// message on stderr after it keeps its place in a merged log.
Term hvf_out_flush_run(Env e, Term* f, IoWork* w) {
  hvf_out_flush();
  return (Term)0;
}

// Hvf.random(len) -> List<U32>: len bytes from the host's entropy source.
Term hvf_random_run(Env e, Term* f, IoWork* w) {
  u64      n   = (u32)f[0];
  uint8_t* buf = io_mem(malloc(n ? n : 1));
  arc4random_buf(buf, n);
  Term xs = io_list(e, (const char*)buf, n);
  free(buf);
  return xs;
}

#include <termios.h>

// When stdin is a terminal it goes raw (keys, Ctrl-C included, go to the
// guest) and is restored at exit.
static struct termios hvf_tty;
static int            hvf_raw;

static void hvf_tty_restore(void) {
  if (hvf_raw) {
    tcsetattr(0, TCSANOW, &hvf_tty);
  }
}

// What raw means (Hvf.tty_mode, src/dev/escape.bend): raw input, and CR LF
// kept on output.
static int hvf_tty_in_raw = 1, hvf_tty_crlf = 1;

static void hvf_tty_raw(void) {
  if (hvf_raw || !hvf_tty_in_raw || !isatty(0) || tcgetattr(0, &hvf_tty) != 0) {
    return;
  }
  struct termios t = hvf_tty;
  cfmakeraw(&t);
  if (hvf_tty_crlf) {
    t.c_oflag |= OPOST | ONLCR;
  }
  if (tcsetattr(0, TCSANOW, &t) == 0) {
    hvf_raw = 1;
    atexit(hvf_tty_restore);
  }
}

// Signals. SIGTERM, SIGINT and SIGHUP go to one thread of their own (every
// other thread blocks them from the start, so no vCPU run and no poll sees
// them), which hands their number to Hvf.signal_wait through a pipe. Until
// Bend waits on them they end the VMM as before, with the terminal restored.
static int        hvf_sig_pipe[2] = {-1, -1};
static atomic_int hvf_sig_armed;
static atomic_uint hvf_sig_mask; // the signals Bend takes (Clients.signals; Hvf.signals)
static sigset_t   hvf_sig_set;

static void* hvf_sig_thread(void* arg) {
  (void)arg;
  for (;;) {
    int sig;
    if (sigwait(&hvf_sig_set, &sig) != 0) {
      continue;
    }
    if (!atomic_load(&hvf_sig_armed) || !(atomic_load(&hvf_sig_mask) & (1u << sig))) {
      hvf_tty_restore();
      signal(sig, SIG_DFL);
      sigset_t one;
      sigemptyset(&one);
      sigaddset(&one, sig);
      pthread_sigmask(SIG_UNBLOCK, &one, NULL);
      raise(sig);
    }
    char c = (char)sig;
    (void)!write(hvf_sig_pipe[1], &c, 1);
  }
  return NULL;
}

__attribute__((constructor)) static void hvf_sig_init(void) {
  sigemptyset(&hvf_sig_set);
  sigaddset(&hvf_sig_set, SIGTERM);
  sigaddset(&hvf_sig_set, SIGINT);
  sigaddset(&hvf_sig_set, SIGHUP);
  if (pipe(hvf_sig_pipe) != 0) {
    return;
  }
  for (int i = 0; i < 2; i++) {
    fcntl(hvf_sig_pipe[i], F_SETFD, FD_CLOEXEC);
    fcntl(hvf_sig_pipe[i], F_SETFL, fcntl(hvf_sig_pipe[i], F_GETFL) | O_NONBLOCK);
  }
  pthread_t t;
  pthread_sigmask(SIG_BLOCK, &hvf_sig_set, NULL);
  if (pthread_create(&t, NULL, hvf_sig_thread, NULL) == 0) {
    pthread_detach(t);
  } else {
    pthread_sigmask(SIG_UNBLOCK, &hvf_sig_set, NULL);
  }
}

static Term hvf_signal_more(Env e, IoWork* w) {
  char c;
  if (read(hvf_sig_pipe[0], &c, 1) != 1) {
    return io_wait_on(w, hvf_sig_pipe[0], POLLIN, 0, hvf_signal_more);
  }
  return (Term)(u32)(unsigned char)c;
}

// Hvf.signals(mask) -> U32: the signals the VMM takes (bit n: signal n;
// src/vmm/clients.bend, Clients.signals), of the ones this thread can catch
// (SIGTERM, SIGINT, SIGHUP); any other keeps its default action. 0.
Term hvf_signals_run(Env e, Term* f, IoWork* w) {
  atomic_store(&hvf_sig_mask, (unsigned)(u32)f[0]);
  return (Term)0;
}

// Hvf.signal_wait() -> U32: from the first call on, SIGTERM, SIGINT and
// SIGHUP no longer end the VMM; parks until one comes and answers its
// number (0xFFFFFFFF when signals could not be set up).
Term hvf_signal_wait_run(Env e, Term* f, IoWork* w) {
  if (hvf_sig_pipe[0] < 0) {
    return (Term)HVF_ERR;
  }
  atomic_store(&hvf_sig_armed, 1);
  return io_wait_on(w, hvf_sig_pipe[0], POLLIN, 0, hvf_signal_more);
}

static Term hvf_stdin_more(Env e, IoWork* w) {
  char    buf[256];
  ssize_t k = read(0, buf, (size_t)w->made);
  if (k < 0 && errno == EAGAIN) {
    return io_wait_on(w, 0, POLLIN, 0, hvf_stdin_more);
  }
  if (k <= 0) {
    return term_pak(CID(Nil), 0);
  }
  if (hvf_trace & 2) {
    fprintf(stderr, "[trace] stdin %zd bytes\n", k);
  }
  return io_list(e, buf, (u64)k);
}

// Hvf.stdin_tty() -> U32: 1 when stdin is a terminal (now raw: every key,
// Ctrl-C included, goes to the guest, and src/dev/escape.bend reads the
// Ctrl-A keys), else 0.
Term hvf_stdin_tty_run(Env e, Term* f, IoWork* w) {
  hvf_tty_raw();
  return (Term)(u32)hvf_raw;
}

// Hvf.stdin_wait(max) -> List<U32>: parks until stdin has bytes and answers
// up to max of them, as typed; [] at end of input (or on an error).
Term hvf_stdin_wait_run(Env e, Term* f, IoWork* w) {
  hvf_tty_raw();
  fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
  w->made = (u32)f[0] < 256 ? (intptr_t)(u32)f[0] : 256;
  return io_wait_on(w, 0, POLLIN, 0, hvf_stdin_more);
}

#define HVF_MAX_DISKS 8
static int hvf_disks[HVF_MAX_DISKS];
// Linux :nocache: the same image opened O_DIRECT (its fd + 1; 0: none), for
// the guest's aligned transfers (hvf_disk_copy_run)
static int hvf_disks_direct[HVF_MAX_DISKS];
static int hvf_ndisks;

// Opens a disk image as src/disk/access.bend says for its use (flags:
// read only, an exclusive or shared lock, a regular file only, no host
// cache); a
// read-write open the host refuses is Bend's to retry read-only (from
// Hvf.disk_err). Its index, or 0xFFFFFFFF.
static int hvf_disk_last_err;

static Term hvf_disk_open_as(Env e, Term path_t, u32 flags) {
  int   ro = (flags & 1) != 0, excl = (flags & 2) != 0, reg = (flags & 4) != 0, nocache = (flags & 8) != 0;
  u64   n;
  char* path = io_cstr(e, path_t, &n);
  int   fd   = -1;
  errno      = EMFILE;
  if (hvf_ndisks < HVF_MAX_DISKS) {
    fd = open(path, (ro ? O_RDONLY : O_RDWR) | O_CLOEXEC);
  }
  hvf_disk_last_err = fd < 0 ? errno : 0;
  // a backing file named inside an image is a regular file, never a device
  // or a FIFO
  struct stat st;
  if (fd >= 0 && reg && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) {
    fprintf(stderr, "bend-vmm: %s: a backing file must be a regular file\n", path);
    close(fd);
    fd = -1;
  }
  // a file system without locks (some network ones) answers ENOTSUP: go on
  if (fd >= 0 && flock(fd, (excl ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
    fprintf(stderr, "bend-vmm: %s is in use by another process\n", path);
    close(fd);
    fd = -1;
  }
  int dfd = -1;
#ifndef __APPLE__
  // :nocache (Access.flags_of, 8) on Linux: a second open with O_DIRECT,
  // which the guest's aligned transfers take (the rest, and the image's
  // own metadata, go through fd); a file system without O_DIRECT (tmpfs
  // before 6.6) keeps the cache
  if (fd >= 0 && nocache) {
    dfd = open(path, (ro ? O_RDONLY : O_RDWR) | O_CLOEXEC | O_DIRECT);
    if (dfd < 0) {
      fprintf(stderr, "bend-vmm: %s: no O_DIRECT here (%s): :nocache has no effect\n", path, strerror(errno));
    }
  }
#endif
  free(path);
  if (fd < 0) {
    return (Term)HVF_ERR;
  }
#ifdef __APPLE__
  // :nocache (Access.flags_of, 8): the image's blocks skip the host's
  // unified buffer cache (aligned transfers; the rest go through it)
  if (nocache) {
    fcntl(fd, F_NOCACHE, 1);
  }
#endif
  hvf_disks_direct[hvf_ndisks] = dfd + 1;
  hvf_disks[hvf_ndisks] = fd;
  return (Term)(u32)hvf_ndisks++;
}

// Hvf.disk_err() -> U32: why the last disk open failed (an errno), or 0.
Term hvf_disk_err_run(Env e, Term* f, IoWork* w) {
  return (Term)(u32)hvf_disk_last_err;
}

// Hvf.disk_open_with(path, flags) -> U32: opens an image the way
// src/disk/access.bend says for its use (Access.flags: 1 read only,
// 2 an exclusive lock, else shared; 4 a regular file only).
Term hvf_disk_open_with_run(Env e, Term* f, IoWork* w) {
  return hvf_disk_open_as(e, f[0], (u32)f[1]);
}


// A failed host read or write of each image since the guest's device last
// asked (Hvf.disk_status): virtio-blk answers that request with IOERR, so a
// full host disk or an I/O error never passes for success.
static int hvf_disk_err[HVF_MAX_DISKS];

static Term hvf_disk_mark(Term id, Term r) {
  if (r == (Term)HVF_ERR && (u32)id < HVF_MAX_DISKS) {
    hvf_disk_err[(u32)id] = 1;
  }
  return r;
}

// Hvf.disk_status(disk) -> U32: 1 when an operation on the image failed
// since the last call, else 0; clears it.
Term hvf_disk_status_run(Env e, Term* f, IoWork* w) {
  u32 i = (u32)f[0];
  if (i >= HVF_MAX_DISKS) {
    return (Term)0;
  }
  int r          = hvf_disk_err[i];
  hvf_disk_err[i] = 0;
  return (Term)(u32)r;
}

static int hvf_disk(Term id) {
  u32 i = (u32)id;
  return i < (u32)hvf_ndisks ? hvf_disks[i] : -1;
}

// Hvf.disk_size(disk) -> List<U32>: [hi, lo] of its size in bytes.
Term hvf_disk_size_run(Env e, Term* f, IoWork* w) {
  struct stat st;
  int         fd = hvf_disk(f[0]);
  uint64_t    sz = fd >= 0 && fstat(fd, &st) == 0 ? (uint64_t)st.st_size : 0;
  uint32_t    ws[2] = {(uint32_t)(sz >> 32), (uint32_t)sz};
  return hvf_words(e, ws, 2);
}

// Hvf.disk_flush(disk) -> U32: the image's writes on stable storage; 0, or
// 0xFFFFFFFF. macOS's fsync only hands them to the drive, which may keep
// them in its cache across a power loss: F_FULLFSYNC empties that too (and
// fsync stays for file systems that refuse it).
Term hvf_disk_flush_run(Env e, Term* f, IoWork* w) {
  int fd = hvf_disk(f[0]);
#ifdef F_FULLFSYNC
  if (fd >= 0 && fcntl(fd, F_FULLFSYNC) == 0) {
    return (Term)0;
  }
#endif
  return hvf_disk_mark(f[0], (Term)(fd >= 0 && fsync(fd) == 0 ? 0 : HVF_ERR));
}

// Hvf.now() -> List<U32>: [hi, lo] of the wall clock in seconds since 1970.
Term hvf_now_run(Env e, Term* f, IoWork* w) {
  uint64_t t     = (uint64_t)time(NULL);
  uint32_t ws[2] = {(uint32_t)(t >> 32), (uint32_t)t};
  return hvf_words(e, ws, 2);
}

// Hvf.disk_read(disk, off_hi, off_lo, len) -> List<U32>: the bytes there,
// short at the end of the image.
Term hvf_disk_read_run(Env e, Term* f, IoWork* w) {
  int      fd  = hvf_disk(f[0]);
  u64      n   = (u32)f[3];
  uint8_t* buf = io_mem(malloc(n ? n : 1));
  ssize_t  k   = fd >= 0 ? pread(fd, buf, n, (off_t)hvf_u64(f[1], f[2])) : -1;
  Term     xs  = io_list(e, (const char*)buf, k > 0 ? (u64)k : 0);
  hvf_disk_mark(f[0], k < 0 ? (Term)HVF_ERR : 0);
  free(buf);
  return xs;
}

// Hvf.disk_write(disk, off_hi, off_lo, bytes) -> U32: 0, or 0xFFFFFFFF.
Term hvf_disk_write_run(Env e, Term* f, IoWork* w) {
  int   fd = hvf_disk(f[0]);
  u64   n;
  char* buf = io_cbuf(e, f[3], &n, CID(Con));
  if (buf == NULL) {
    return (Term)HVF_ERR;
  }
  ssize_t k = fd >= 0 ? pwrite(fd, buf, n, (off_t)hvf_u64(f[1], f[2])) : -1;
  free(buf);
  return hvf_disk_mark(f[0], (Term)(k == (ssize_t)n ? 0 : HVF_ERR));
}

// Pieces of guest memory as the effects below take them: each an address
// (8 bytes) and a length (4), little-endian. Fills hva/len with at most max
// of them; the count, or -1 when one leaves RAM or the list is malformed.
static int hvf_iovs(const char* b, u64 nb, uint8_t** hva, u64* len, int max) {
  if (b == NULL || nb % 12 != 0 || nb / 12 > (u64)max) {
    return -1;
  }
  int n = (int)(nb / 12);
  for (int i = 0; i < n; i++) {
    const uint8_t* p   = (const uint8_t*)b + 12 * i;
    uint64_t       gpa = 0;
    uint32_t       l   = 0;
    for (int j = 0; j < 8; j++) {
      gpa |= (uint64_t)p[j] << (8 * j);
    }
    for (int j = 0; j < 4; j++) {
      l |= (uint32_t)p[8 + j] << (8 * j);
    }
    len[i] = l;
    hva[i] = hvf_ptr(gpa, l);
    if (hva[i] == NULL) {
      return -1;
    }
  }
  return n;
}
#define HVF_MAX_IOVS 1024

// Join only consecutive pieces in transfer order. The validated RAM
// ranges may overlap, repeat or run backwards. Keep those separate so
// a short transfer still describes the same prefix of the guest request.
static inline int hvf_iov_append(struct iovec* v, int count, uint8_t* addr, u64 len) {
  if (count && (uintptr_t)v[count - 1].iov_base + v[count - 1].iov_len == (uintptr_t)addr) {
    v[count - 1].iov_len += len;
    return count;
  }
  v[count].iov_base = addr;
  v[count].iov_len = len;
  return count + 1;
}

// Mark only bytes actually written into RAM, after the read. An error
// or EOF writes nothing. Settling must not consume marks before the IO.
static inline void hvf_iov_wrote(const struct iovec* v, int count, ssize_t bytes) {
#ifdef __APPLE__
  for (int i = 0; i < count && bytes > 0; i++) {
    size_t n = v[i].iov_len < (size_t)bytes ? v[i].iov_len : (size_t)bytes;
    hvf_wrote(v[i].iov_base, n);
    bytes -= (ssize_t)n;
  }
#else
  (void)v;
  (void)count;
  (void)bytes;
#endif
}

static inline ssize_t hvf_iov_transfer(int fd, int out, struct iovec* v, int count, off_t off) {
  if (count == 1) {
    return out ? pwrite(fd, v->iov_base, v->iov_len, off) : pread(fd, v->iov_base, v->iov_len, off);
  }
  return out ? pwritev(fd, v, count, off) : preadv(fd, v, count, off);
}

#if defined(__linux__) && defined(__GLIBC__) && defined(__USE_GNU) && !defined(HVF_PREADV2)
#if __GLIBC_PREREQ(2, 26)
#define HVF_PREADV2 preadv2
#endif
#endif

// Linux 6.14+ can avoid retaining pages brought in by this read while
// leaving existing cached pages alone. Keep the hint per open file so
// older kernels and filesystems pay for at most one rejected request.
static inline ssize_t hvf_file_transfer(int fd, int out, struct iovec* v, int count, off_t off, int* hint) {
#ifdef HVF_PREADV2
  if (hint && *hint && !out && off >= 0) {
    // RWF_DONTCACHE from linux/fs.h. Older libc headers omit the name.
    ssize_t k = HVF_PREADV2(fd, v, count, off, 0x80);
    if (k >= 0 || (errno != EOPNOTSUPP && errno != ENOSYS && errno != EINVAL && errno != EPERM)) return k;
    *hint = 0;
  }
#else
  (void)hint;
#endif
  return hvf_iov_transfer(fd, out, v, count, off);
}

// Moves bytes between fd at off and the pieces, in order: out writes them to
// fd, else reads fd into them, stopping at the end of the file (fill: zeros
// the rest). The count moved; -1 (errno set) when nothing could be.
static int64_t hvf_iov_io(int fd, int out, off_t off, uint8_t** hva, u64* len, int n, int fill, int* hint) {
  int64_t done = 0, skip = 0;
  int     eof  = 0;
  // several pieces (a request of many segments) go in one call; what it
  // leaves (a short read at the end of the file, a short write) goes piece
  // by piece below
  if (n > 1) {
    struct iovec v[HVF_MAX_IOVS];
    u64          total = 0;
    int          count = 0;
    for (int i = 0; i < n; i++) {
      count = hvf_iov_append(v, count, hva[i], len[i]);
      total += len[i];
    }
    ssize_t k;
    do {
      k = hvf_file_transfer(fd, out, v, count, off, hint);
    } while (k < 0 && errno == EINTR);
    if (k >= 0 && (u64)k == total) {
      if (!out) hvf_iov_wrote(v, count, k);
      return k;
    }
    skip = k > 0 ? k : 0;
  }
  for (int i = 0; i < n; i++) {
    u64 got = 0;
    if (skip > 0) {
      got = (u64)skip < len[i] ? (u64)skip : len[i];
      skip -= (int64_t)got;
      done += (int64_t)got;
    }
    while (!eof && got < len[i]) {
      struct iovec piece = {hva[i] + got, len[i] - got};
      ssize_t k = hvf_file_transfer(fd, out, &piece, 1, off + (off_t)done, hint);
      if (k < 0 && errno == EINTR) {
        continue;
      }
      if (k < 0 && done == 0) {
        return -1;
      }
      if (k <= 0) {
        eof = 1;
        break;
      }
      got += (u64)k;
      done += k;
    }
    if (fill && got < len[i]) {
      memset(hva[i] + got, 0, len[i] - got);
    }
    if (!out) hvf_wrote(hva[i], fill ? len[i] : got);
  }
  return done;
}

// A pack's files (src/disk/pack.bend): descriptor slots, each holding one
// entry's file under the key Bend gave it (0: none). Bend picks the slot,
// decides whether a reopened file is the one it added, and splits reads;
// C opens, reports what fstat says, and moves bytes.
#define HVF_PACK_SLOTS 64
static struct {
  uint32_t key;
  int      fd, hint;
} hvf_pack[HVF_PACK_SLOTS];

static void hvf_pack_drop(u32 slot) {
  if (hvf_pack[slot].key != 0) {
    close(hvf_pack[slot].fd);
    hvf_pack[slot].key = 0;
  }
}

// Hvf.pack_open(slot, key, path, flags) -> List<U32>: opens path read-only
// into slot as key (the slot's last file closed first): [0, dev hi, lo, ino
// hi, lo, size hi, lo, mtime hi, lo, mtime ns], or [errno]. As --disk :ro
// (src/disk/access.bend's flags): a shared lock that a writer's refuses, and
// with flag 4 a regular file only (never blocks on a FIFO: O_NONBLOCK).
// Flag 8 requests uncached reads when supported by the host.
Term hvf_pack_open_run(Env e, Term* f, IoWork* w) {
  u32   slot = (u32)f[0], key = (u32)f[1], flags = (u32)f[3];
  u64   n;
  char* path = io_cstr(e, f[2], &n);
  int   err  = 0;
  struct stat st;
  int   fd = slot < HVF_PACK_SLOTS && key != 0 ? open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : (errno = EINVAL, -1);
  free(path);
  if (slot < HVF_PACK_SLOTS) {
    hvf_pack_drop(slot);
  }
  if (fd < 0) {
    err = errno;
  } else if (fstat(fd, &st) != 0) {
    err = errno;
  } else if ((flags & 4) && !S_ISREG(st.st_mode)) {
    err = EINVAL;
  } else if (flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
    err = EBUSY;
  }
  if (err) {
    if (fd >= 0) {
      close(fd);
    }
    uint32_t ws[1] = {(uint32_t)err};
    return hvf_words(e, ws, 1);
  }
  hvf_pack[slot].key = key;
  hvf_pack[slot].fd  = fd;
  hvf_pack[slot].hint = (flags & 8) != 0;
#ifdef __APPLE__
  if (hvf_pack[slot].hint) (void)fcntl(fd, F_NOCACHE, 1);
#endif
#ifdef __APPLE__
  uint64_t ms = (uint64_t)st.st_mtimespec.tv_sec, mn = (uint64_t)st.st_mtimespec.tv_nsec;
#else
  uint64_t ms = (uint64_t)st.st_mtim.tv_sec, mn = (uint64_t)st.st_mtim.tv_nsec;
#endif
  uint64_t dev = (uint64_t)st.st_dev, ino = (uint64_t)st.st_ino, size = (uint64_t)st.st_size;
  uint32_t ws[10] = {0, (uint32_t)(dev >> 32), (uint32_t)dev, (uint32_t)(ino >> 32), (uint32_t)ino,
                     (uint32_t)(size >> 32), (uint32_t)size, (uint32_t)(ms >> 32), (uint32_t)ms, (uint32_t)mn};
  return hvf_words(e, ws, 10);
}

// Hvf.pack_read(slot, key, off_hi, off_lo, iovs) -> U32: reads the file slot
// holds into the pieces of guest memory iovs (as Hvf.disk_copy takes them)
// from the offset, stopping at its end: the bytes moved; 0xFFFFFFFF when the
// slot does not hold key, 0xFFFFFFFE when the read failed.
Term hvf_pack_read_run(Env e, Term* f, IoWork* w) {
  static uint8_t* hva[HVF_MAX_IOVS];
  static u64      len[HVF_MAX_IOVS];
  u32             slot = (u32)f[0], key = (u32)f[1];
  if (slot >= HVF_PACK_SLOTS || key == 0 || hvf_pack[slot].key != key) {
    return (Term)0xFFFFFFFFu;
  }
  u64   nb;
  char* b = io_cbuf(e, f[4], &nb, CID(Con));
  int   n = hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS);
  free(b);
  int64_t k = n < 0 ? -1 : hvf_iov_io(hvf_pack[slot].fd, 0, (off_t)hvf_u64(f[2], f[3]), hva, len, n, 0, &hvf_pack[slot].hint);
  return (Term)(k < 0 || k >= 0xFFFFFFFEll ? 0xFFFFFFFEu : (uint32_t)k);
}

// Hvf.pack_close(slot, key) -> U32: closes the file slot holds when it holds key.
Term hvf_pack_close_run(Env e, Term* f, IoWork* w) {
  u32 slot = (u32)f[0], key = (u32)f[1];
  if (slot < HVF_PACK_SLOTS && key != 0 && hvf_pack[slot].key == key) {
    hvf_pack_drop(slot);
  }
  return (Term)0;
}

// Hvf.disk_copy(disk, dir, off_hi, off_lo, iovs) -> U32: moves bytes between
// disk image `disk` from the offset and the pieces of guest memory iovs, none
// of them through Bend: dir 0 reads the disk into RAM, 1 writes RAM to the
// disk. One vectored call: 0 when it moved every byte; else 0xFFFFFFFF, and
// what it did waits in Hvf.disk_short (Bend decides what follows:
// src/host/transfer.bend).
// (on cache lines of their own, as hvf_con: no hot global shares them)
static struct {
  uint32_t moved[HVF_MAX_DISKS], err[HVF_MAX_DISKS];
  int64_t  lim;
  u64      calls;
} hvf_dshort __attribute__((aligned(128))) = {{0}, {0}, -1, 0};
static u64 hvf_short_cap(void);
Term hvf_disk_copy_run(Env e, Term* f, IoWork* w) {
  static uint8_t* hva[HVF_MAX_IOVS];
  static u64      len[HVF_MAX_IOVS];
  int             fd  = hvf_disk(f[0]);
  int             out = (u32)f[1] != 0;
  off_t           off = (off_t)hvf_u64(f[2], f[3]);
  u64             nb;
  char*           b = io_cbuf(e, f[4], &nb, CID(Con));
  int             n = hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS);
  free(b);
  ssize_t k   = -1;
  int     err = fd < 0 ? EBADF : EINVAL;
  if (fd >= 0 && n >= 0) {
    struct iovec v[HVF_MAX_IOVS];
    u64          want = 0, cap = hvf_short_cap(), cap0 = cap, mis = (u64)off;
    int          count = 0;
    for (int i = 0; i < n; i++) {
      u64 take = len[i] < cap ? len[i] : cap;
      count = hvf_iov_append(v, count, hva[i], take);
      cap -= take;
      want += len[i];
      mis |= (u64)(uintptr_t)hva[i] | len[i];
    }
    // a :nocache image on Linux: an aligned transfer skips the page cache
    // (O_DIRECT); one it refuses goes through the cache
    u32 di  = (u32)f[0];
    int dfd = di < (u32)hvf_ndisks && cap == cap0 - want && (mis & 4095) == 0 ? hvf_disks_direct[di] - 1 : -1;
    k       = -1;
    errno   = EINVAL;
    if (dfd >= 0 && cap0 != 0) {
      do {
        k = hvf_iov_transfer(dfd, out, v, count, off);
      } while (k < 0 && errno == EINTR);
    }
    if (k < 0 && errno == EINVAL) {
      k = cap0 == 0 && (errno = EINTR) ? -1 : hvf_iov_transfer(fd, out, v, count, off);
    }
    err = errno;
    if (!out) hvf_iov_wrote(v, count, k);
    if (k >= 0 && (u64)k == want) {
      return (Term)0;
    }
  }
  u32 d = (u32)f[0];
  if (d < HVF_MAX_DISKS) {
    hvf_dshort.moved[d] = k > 0 ? (uint32_t)k : 0;
    hvf_dshort.err[d] = k < 0 ? (uint32_t)err : 0;
  }
  return (Term)HVF_ERR;
}

// Disk images by layout (src/disk)
// ================================

// Hvf.zero_ram(iovs) -> U32: zeros over the pieces of guest memory.
Term hvf_zero_ram_run(Env e, Term* f, IoWork* w) {
  static uint8_t* hva[HVF_MAX_IOVS];
  static u64      len[HVF_MAX_IOVS];
  u64             nb;
  char*           b = io_cbuf(e, f[0], &nb, CID(Con));
  int             n = hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS);
  free(b);
  for (int i = 0; i < n; i++) {
    memset(hva[i], 0, len[i]);
    hvf_wrote(hva[i], len[i]);
  }
  return (Term)(n < 0 ? HVF_ERR : 0);
}

// Hvf.disk_alloc(disk, len) -> List<U32>: grows the image by len zero bytes
// from the first multiple of len at or past its end: [hi, lo] of that start,
// or [] when it cannot.
Term hvf_disk_alloc_run(Env e, Term* f, IoWork* w) {
  int         fd  = hvf_disk(f[0]);
  u64         len = (u32)f[1];
  struct stat st;
  if (fd < 0 || len == 0 || fstat(fd, &st) != 0) {
    hvf_disk_mark(f[0], (Term)HVF_ERR);
    return term_pak(CID(Nil), 0);
  }
  uint64_t at = ((uint64_t)st.st_size + len - 1) / len * len;
  if (ftruncate(fd, (off_t)(at + len)) != 0) {
    hvf_disk_mark(f[0], (Term)HVF_ERR);
    return term_pak(CID(Nil), 0);
  }
  uint32_t ws[2] = {(uint32_t)(at >> 32), (uint32_t)at};
  return hvf_words(e, ws, 2);
}

// Hvf.disk_xcopy(src, soff_hi, soff_lo, dst, doff_hi, doff_lo, len) -> U32:
// copies len bytes between images (zeros past src's end); 0, or 0xFFFFFFFF.
Term hvf_disk_xcopy_run(Env e, Term* f, IoWork* w) {
  int      sfd = hvf_disk(f[0]), dfd = hvf_disk(f[3]);
  uint64_t so = hvf_u64(f[1], f[2]), dof = hvf_u64(f[4], f[5]);
  u64      n   = (u32)f[6];
  if (sfd < 0 || dfd < 0) {
    return hvf_disk_mark(f[3], (Term)HVF_ERR);
  }
  uint8_t* buf = io_mem(calloc(1, n ? n : 1));
  ssize_t  k   = pread(sfd, buf, n, (off_t)so);
  int      ok  = k >= 0 && pwrite(dfd, buf, n, (off_t)dof) == (ssize_t)n;
  free(buf);
  return hvf_disk_mark(f[3], (Term)(ok ? 0 : HVF_ERR));
}

// The raw-deflate stream of clen bytes at off in image fd, inflated into a
// new buffer of room bytes (zeros past its end); NULL on an error.
static uint8_t* hvf_inflate_at(int fd, uint64_t off, u64 clen, u64 room) {
  uint8_t* in  = io_mem(malloc(clen ? clen : 1));
  uint8_t* out = io_mem(calloc(1, room ? room : 1));
  ssize_t  k   = fd >= 0 ? pread(fd, in, clen, (off_t)off) : -1;
  int64_t  m   = k > 0 ? hvf_inflate(in, (uint64_t)k, out, room, -12) : -1;
  free(in);
  if (m < 0) {
    free(out);
    return NULL;
  }
  return out;
}

// Hvf.inflate_ram(disk, off_hi, off_lo, clen, skip, iovs) -> U32: inflates
// a compressed cluster and copies its bytes from skip on over the pieces of
// guest memory; 0, or 0xFFFFFFFF.
Term hvf_inflate_ram_run(Env e, Term* f, IoWork* w) {
  static uint8_t* hva[HVF_MAX_IOVS];
  static u64      len[HVF_MAX_IOVS];
  u64             nb;
  char*           b = io_cbuf(e, f[5], &nb, CID(Con));
  int             n = hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS);
  free(b);
  u64 skip = (u32)f[4], total = 0;
  for (int i = 0; i < n; i++) {
    total += len[i];
  }
  uint8_t* c = n < 0 ? NULL : hvf_inflate_at(hvf_disk(f[0]), hvf_u64(f[1], f[2]), (u32)f[3], skip + total);
  if (!c) {
    return hvf_disk_mark(f[0], (Term)HVF_ERR);
  }
  u64 at = 0;
  for (int i = 0; i < n; at += len[i], i++) {
    memcpy(hva[i], c + skip + at, len[i]);
    hvf_wrote(hva[i], len[i]);
  }
  free(c);
  return (Term)0;
}

// Hvf.inflate_disk(disk, off_hi, off_lo, clen, dst, doff_hi, doff_lo, skip,
// len) -> U32: inflates a compressed cluster into image dst: its len bytes
// from skip on, at doff.
Term hvf_inflate_disk_run(Env e, Term* f, IoWork* w) {
  u64      skip = (u32)f[7], n = (u32)f[8];
  int      dfd  = hvf_disk(f[4]);
  uint8_t* c    = hvf_inflate_at(hvf_disk(f[0]), hvf_u64(f[1], f[2]), (u32)f[3], skip + n);
  int      ok   = c && dfd >= 0 && pwrite(dfd, c + skip, n, (off_t)hvf_u64(f[5], f[6])) == (ssize_t)n;
  free(c);
  return hvf_disk_mark(f[4], (Term)(ok ? 0 : HVF_ERR));
}

// Network (the host end of src/net/nat.bend)
// ============================================
//
// TCP connections are keyed by the NAT's connection number, UDP flows by a
// flow number of their own (one connected socket per guest port, address
// and port). Addresses here are the host's: the Bend side maps the guest's
// view to them and back (src/net/addr.bend).
//
// No effect here waits in its run function: the event loop serves every
// vCPU. Guest data a TCP socket does not take at once waits in the socket's
// pending buffer, sent by a flusher (Hvf.tcp_flush) as the socket turns
// writable; a shutdown or close the NAT asks for meanwhile happens once the
// data is out.

#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/resource.h>

#define HVF_MAX_SOCKS 1024

#ifdef MSG_NOSIGNAL
#define HVF_NOSIG MSG_NOSIGNAL
#else
#define HVF_NOSIG 0 // macOS: SO_NOSIGPIPE on the socket
#endif

// The NAT's host-side limits are Bend's (src/net/limits.bend, which says
// what each one means), handed over once at startup by Hvf.net_limits;
// these are the same numbers until then. Per TCP connection: HVF_WCAP
// pending bytes block the guest, HVF_WHARD or HVF_WSTALL ns with no byte
// taken reset it, the flusher looks every HVF_WTICK ns. Over all
// connections: HVF_WBUDGET blocks, HVF_WALL resets. A close with data
// pending lingers HVF_WLINGER ns, at most HVF_WLINGER_MAX at once. UDP: at
// most HVF_UDP_MAX flows, each closed after HVF_UDP_IDLE ns idle.
static struct {
  u64 wcap, whard, wstall, wtick, wbudget, wall, wlinger, wlinger_max, udp_max, udp_idle;
} hvf_lim = {4ull << 20, 32ull << 20, 60000000000ull, 100000000ull, 64ull << 20, 96ull << 20, 30000000000ull, 64, 128,
             60000000000ull};
#define HVF_WCAP        hvf_lim.wcap
#define HVF_WHARD       hvf_lim.whard
#define HVF_WSTALL      hvf_lim.wstall
#define HVF_WTICK       hvf_lim.wtick
#define HVF_WBUDGET     hvf_lim.wbudget
#define HVF_WALL        hvf_lim.wall
#define HVF_WLINGER     hvf_lim.wlinger
#define HVF_WLINGER_MAX hvf_lim.wlinger_max
#define HVF_UDP_MAX     hvf_lim.udp_max
#define HVF_UDP_IDLE    hvf_lim.udp_idle

// Hvf.snap_plans(gic, regs) -> U32: takes what a snapshot keeps (see
// hvf_reg_plan), once at startup.
Term hvf_snap_plans_run(Env e, Term* f, IoWork* w) {
  free(hvf_gic_plan);
  free(hvf_reg_plan);
  hvf_gic_plan = hvf_u32s(e, f[0], &hvf_ngic_plan);
  hvf_reg_plan = hvf_u32s(e, f[1], &hvf_nreg_plan);
  return (Term)0;
}

// Hvf.net_limits(words) -> U32: takes the limits (Lim.wire: seven 64-bit
// values as hi, lo, two counts, one more 64-bit value). 0, or EINVAL for a
// list of another length.
Term hvf_net_limits_run(Env e, Term* f, IoWork* w) {
  u64       n;
  uint32_t* ws = hvf_u32s(e, f[0], &n);
  if (n != 18) {
    free(ws);
    return (Term)(u32)EINVAL;
  }
  u64 v[7];
  for (int i = 0; i < 7; i++) {
    v[i] = ((u64)ws[2 * i] << 32) | ws[2 * i + 1];
  }
  hvf_lim.wcap        = v[0];
  hvf_lim.whard       = v[1];
  hvf_lim.wstall      = v[2];
  hvf_lim.wtick       = v[3];
  hvf_lim.wbudget     = v[4];
  hvf_lim.wall        = v[5];
  hvf_lim.wlinger     = v[6];
  hvf_lim.wlinger_max = ws[14];
  hvf_lim.udp_max     = ws[15];
  hvf_lim.udp_idle    = ((u64)ws[16] << 32) | ws[17];
  free(ws);
  return (Term)0;
}

typedef struct {
  int      used;
  uint32_t key;     // conn id (TCP, vsock) or flow number (UDP)
  int      udp;
  int      fd;
  int      parked;  // how many effects wait on this socket in the event loop
  int      closing; // closed while parked: the last parked effect closes fd
  // TCP data held for the guest (Hvf.tcp_fill): rlen bytes, copied into
  // guest memory by Hvf.net_copy (perhaps more than once) until
  // Hvf.tcp_release empties the hold and writes to wake[1]
  uint8_t* rbuf;
  uint32_t rlen;
  int      wake[2];
  // guest data not yet sent: wbuf[woff..wlen) of wsize; wlast: when the
  // socket last took a byte
  uint8_t* wbuf;
  u64      woff, wlen, wsize, wlast;
  uint8_t  flushing; // a flusher runs (Hvf.tcp_flush)
  uint8_t  blocked;  // the NAT was told TcpBlocked
  uint8_t  wshut;    // shut down once the data is out
  uint8_t  wclose;   // closed once the data is out
  uint8_t  wreset;   // over HVF_WHARD or HVF_WALL: the flusher resets it
  u64      wdead;    // wclose: the socket is reset at this time
  int      fds;      // descriptors counted for it (hvf_fd_used)
  // UDP: the guest's port, the host's address and port, the last datagram
  uint32_t uport, uip, urport;
  u64      ulast;
} HvfSock;

static HvfSock  hvf_socks[HVF_MAX_SOCKS];
static uint32_t hvf_dns;

// The host's resolver (src/net/addr.bend reads /etc/resolv.conf), kept here
// for the Bend side's address mapping (Hvf.set_dns, Hvf.dns).
static uint32_t hvf_dns = 0x01010101u;

// Hvf.set_dns(ip) -> U32
Term hvf_set_dns_run(Env e, Term* f, IoWork* w) {
  hvf_dns = (u32)f[0];
  return (Term)0;
}

// Hvf.dns() -> U32
Term hvf_dns_run(Env e, Term* f, IoWork* w) {
  return (Term)hvf_dns;
}

// Descriptors. Bend's runtime waits on parked effects with select(). On
// Linux it sizes its fd sets by the top descriptor, so any descriptor is
// fine; on macOS select() fails with EINVAL for nfds > FD_SETSIZE (1024)
// and the runtime then aborts ("the poller failed"), so the kernel must
// never hand out a larger descriptor. The soft limit is Bend's to choose
// (src/net/fds.bend, Fds.soft, from Hvf.nofile), set by Hvf.set_nofile at
// startup. Either way the socket table (NAT
// connections and flows, vsock) holds at most hvf_fd_room descriptors: the
// rest (src/net/fds.bend: 128, or half of a small limit) stays for disks, the control
// socket, shares, pipes and the runtime. A new guest flow past hvf_fd_room
// is refused (a RST, or a dropped datagram) before socket() could fail with
// EMFILE. A NAT connection counts 3 (its socket and the wake pipe
// Hvf.tcp_fill may make), anything else 1.
#ifdef __APPLE__
#define HVF_FD_TOP 1024 // FD_SETSIZE
#else
#define HVF_FD_TOP 65536
#endif
// The budget is Bend's (src/net/fds.bend, from Hvf.fd_limit): none until
// Hvf.fd_room hands it over at startup.
static int hvf_fd_limit = 1024;
static int hvf_fd_room;
static int hvf_fd_used;

static u32 hvf_rlim32(rlim_t v) {
  return v == RLIM_INFINITY || v > 0xffffffffu ? 0xffffffffu : (u32)v;
}

// Hvf.nofile() -> List<U32>: [soft limit, hard limit (4294967295 for
// unlimited or more), the poller's top (HVF_FD_TOP), 1 when the soft limit
// must be no more than it (macOS)]; src/net/fds.bend (Fds.soft) decides.
Term hvf_nofile_run(Env e, Term* f, IoWork* w) {
  struct rlimit r = {1024, 1024};
  getrlimit(RLIMIT_NOFILE, &r);
#ifdef __APPLE__
  uint32_t ws[4] = {hvf_rlim32(r.rlim_cur), hvf_rlim32(r.rlim_max), HVF_FD_TOP, 1};
#else
  uint32_t ws[4] = {hvf_rlim32(r.rlim_cur), hvf_rlim32(r.rlim_max), HVF_FD_TOP, 0};
#endif
  return hvf_words(e, ws, 4);
}

// Hvf.set_nofile(n) -> U32: sets the soft limit to n (4294967295:
// unlimited) and answers the descriptors this process may then hold, at
// most HVF_FD_TOP (the budget counts no more, even when Linux's soft limit
// is higher: the table, HVF_MAX_SOCKS, bounds it below that anyway).
Term hvf_set_nofile_run(Env e, Term* f, IoWork* w) {
  struct rlimit r;
  if (getrlimit(RLIMIT_NOFILE, &r) != 0) {
    return (Term)(u32)1024;
  }
  rlim_t want = (u32)f[0] == 0xffffffffu ? RLIM_INFINITY : (rlim_t)(u32)f[0];
  if (r.rlim_cur != want) {
    r.rlim_cur = want;
    if (setrlimit(RLIMIT_NOFILE, &r) != 0) {
      getrlimit(RLIMIT_NOFILE, &r);
    }
  }
  hvf_fd_limit = (int)(r.rlim_cur != RLIM_INFINITY && r.rlim_cur < HVF_FD_TOP ? r.rlim_cur : HVF_FD_TOP);
  return (Term)(u32)hvf_fd_limit;
}

// Hvf.fd_room(n) -> U32: guest flows may hold n descriptors (Fds.room). 0.
Term hvf_fd_room_run(Env e, Term* f, IoWork* w) {
  u32 n       = (u32)f[0];
  hvf_fd_room = n > (u32)hvf_fd_limit ? hvf_fd_limit : (int)n;
  return (Term)0;
}

// Whether the socket table may take n more descriptors.
static int hvf_fd_has(int n) {
  return hvf_fd_used + n <= hvf_fd_room;
}

static HvfSock* hvf_sock(uint32_t key, int udp) {
  for (int i = 0; i < HVF_MAX_SOCKS; i++) {
    if (hvf_socks[i].used && !hvf_socks[i].closing && hvf_socks[i].key == key && hvf_socks[i].udp == udp) {
      return &hvf_socks[i];
    }
  }
  return NULL;
}

// Files socket fd under key, counting fds descriptors for it (hvf_fd_has);
// NULL when the table is full.
static HvfSock* hvf_sock_new(uint32_t key, int udp, int fd, int fds) {
  if (!hvf_fd_has(fds)) {
    return NULL;
  }
  for (int i = 0; i < HVF_MAX_SOCKS; i++) {
    if (!hvf_socks[i].used) {
      hvf_socks[i] = (HvfSock){.used = 1, .key = key, .udp = udp, .fd = fd, .wake = {-1, -1}, .fds = fds};
      hvf_fd_used += fds;
      return &hvf_socks[i];
    }
  }
  return NULL;
}

static u64 hvf_wtotal; // pending guest data over all connections

// The bytes the socket has not taken yet.
static u64 hvf_wpend(HvfSock* k) {
  return k->wlen - k->woff;
}

static void hvf_wdrop(HvfSock* k) {
  hvf_wtotal -= hvf_wpend(k);
  free(k->wbuf);
  k->wbuf = NULL;
  k->woff = k->wlen = k->wsize = 0;
}

// Closing a socket that an effect is parked on would pull the fd out from
// under the event loop's poll. Instead it is shut down, which wakes the
// parked effects, and the last of them closes it (hvf_sock_woke).
static void hvf_sock_release(HvfSock* k) {
  close(k->fd);
  if (k->wake[0] >= 0) {
    close(k->wake[0]);
    close(k->wake[1]);
  }
  free(k->rbuf);
  hvf_wdrop(k);
  hvf_fd_used -= k->fds;
  *k = (HvfSock){.wake = {-1, -1}};
}

static void hvf_sock_free(HvfSock* k) {
  if (k->parked) {
    shutdown(k->fd, SHUT_RDWR);
    if (k->wake[1] >= 0) {
      (void)!write(k->wake[1], "x", 1); // an effect may wait on wake[0]
    }
    k->closing = 1;
    k->key     = 0xffffffffu; // no longer found by key
    return;
  }
  hvf_sock_release(k);
}

// A parked effect woke: if its socket was closed meanwhile, answer 1 (the
// effect then reports EOF), the last one to wake finishing the close.
static int hvf_sock_woke(HvfSock* k) {
  k->parked--;
  if (k->closing) {
    if (k->parked == 0) {
      hvf_sock_release(k);
    }
    return 1;
  }
  return 0;
}

// The table entry a parked effect stored by index (w->made).
static HvfSock* hvf_sock_at(IoWork* w) {
  return &hvf_socks[w->made];
}

static struct sockaddr_in hvf_addr(uint32_t ip, uint32_t port) {
  struct sockaddr_in a = {0};
  a.sin_family      = AF_INET;
  a.sin_port        = htons((uint16_t)port);
  a.sin_addr.s_addr = htonl(ip);
  return a;
}

// Hvf.tcp_connect(conn, ip, port) -> U32: starts a non-blocking connect; 0,
// or an errno. Hvf.tcp_wait answers when it completes.
Term hvf_tcp_connect_run(Env e, Term* f, IoWork* w) {
  if (!hvf_fd_has(3)) {
    return (Term)(u32)EMFILE;
  }
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd >= 0) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  if (fd < 0) {
    return (Term)(u32)errno;
  }
  fcntl(fd, F_SETFL, O_NONBLOCK);
  int one = 1;
#ifdef SO_NOSIGPIPE
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  struct sockaddr_in a = hvf_addr((u32)f[1], (u32)f[2]);
  if (connect(fd, (struct sockaddr*)&a, sizeof a) != 0 && errno != EINPROGRESS) {
    int err = errno;
    close(fd);
    return (Term)(u32)err;
  }
  if (!hvf_sock_new((u32)f[0], 0, fd, 3)) {
    close(fd);
    return (Term)(u32)EMFILE;
  }
  return (Term)0;
}

static Term hvf_tcp_wait_more(Env e, IoWork* w) {
  HvfSock* k = hvf_sock_at(w);
  if (hvf_sock_woke(k)) {
    return (Term)(u32)ECONNABORTED;
  }
  int       err = 0;
  socklen_t len = sizeof err;
  getsockopt(k->fd, SOL_SOCKET, SO_ERROR, &err, &len);
  return (Term)(u32)err;
}

// Hvf.tcp_wait(conn) -> U32: parks until the connect finishes; 0, or an errno.
Term hvf_tcp_wait_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (!k) {
    return (Term)(u32)ECONNABORTED;
  }
  w->made = (intptr_t)(k - hvf_socks);
  k->parked++;
  return io_wait_on(w, k->fd, POLLOUT, 0, hvf_tcp_wait_more);
}

static Term hvf_tcp_recv_more(Env e, IoWork* w) {
  HvfSock* k = hvf_sock_at(w);
  if (hvf_sock_woke(k)) {
    return term_pak(CID(Nil), 0);
  }
  char    buf[16384];
  ssize_t n = recv(k->fd, buf, sizeof buf, 0);
  if (n < 0 && errno == EAGAIN) {
    k->parked++;
    return io_wait_on(w, k->fd, POLLIN, 0, hvf_tcp_recv_more);
  }
  return n > 0 ? io_list(e, buf, (u64)n) : term_pak(CID(Nil), 0);
}

// Hvf.tcp_recv(conn) -> List<U32>: parks until data arrives; [] at EOF, on
// an error, or once the connection is closed.
Term hvf_tcp_recv_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (!k) {
    return term_pak(CID(Nil), 0);
  }
  w->made = (intptr_t)(k - hvf_socks);
  k->parked++;
  return io_wait_on(w, k->fd, POLLIN, 0, hvf_tcp_recv_more);
}

// The most the host holds for a TCP connection: four of the largest
// segments to the guest (65495 bytes: its IPv4 packet, 20 + 20 header bytes,
// stays within 65535), so the NAT sends the next ones while the guest
// acknowledges the first (one segment at a time held the download to about
// 360 MB/s on an M2 Pro; four reach about 650).
#define HVF_RBUF (4 * 65495)

static Term hvf_tcp_fill_read(Env e, IoWork* w) {
  HvfSock* k = hvf_sock_at(w);
  if (hvf_sock_woke(k)) {
    return (Term)0;
  }
  ssize_t n = recv(k->fd, k->rbuf, HVF_RBUF, 0);
  if (n < 0 && errno == EAGAIN) {
    k->parked++;
    return io_wait_on(w, k->fd, POLLIN, 0, hvf_tcp_fill_read);
  }
  k->rlen = n > 0 ? (uint32_t)n : 0;
  if (hvf_trace & 2) {
    fprintf(stderr, "[trace] tcp %u: holds %u\n", k->key, k->rlen);
  }
  return (Term)k->rlen;
}

static Term hvf_tcp_fill_taken(Env e, IoWork* w) {
  HvfSock* k = hvf_sock_at(w);
  char     b[64];
  while (read(k->wake[0], b, sizeof b) > 0) {
  }
  if (hvf_sock_woke(k)) {
    return (Term)0;
  }
  k->parked++;
  if (k->rlen) {
    return io_wait_on(w, k->wake[0], POLLIN, 0, hvf_tcp_fill_taken);
  }
  return io_wait_on(w, k->fd, POLLIN, 0, hvf_tcp_fill_read);
}

// Hvf.tcp_fill(conn) -> U32: once the hold is released (Hvf.tcp_release),
// parks until the socket has data and holds up to HVF_RBUF
// bytes of it for the guest: their count; 0 at EOF, on an error, or once the
// connection is closed.
Term hvf_tcp_fill_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (!k) {
    return (Term)0;
  }
  if (!k->rbuf) {
    k->rbuf = io_mem(malloc(HVF_RBUF));
    if (pipe(k->wake) != 0) {
      return (Term)0;
    }
    for (int i = 0; i < 2; i++) {
      fcntl(k->wake[i], F_SETFD, FD_CLOEXEC);
      fcntl(k->wake[i], F_SETFL, O_NONBLOCK);
    }
  }
  w->made = (intptr_t)(k - hvf_socks);
  k->parked++;
  if (k->rlen) {
    return io_wait_on(w, k->wake[0], POLLIN, 0, hvf_tcp_fill_taken);
  }
  return io_wait_on(w, k->fd, POLLIN, 0, hvf_tcp_fill_read);
}

// Hvf.net_copy(conn, off, iovs) -> U32: copies the bytes from offset off of
// what the host holds for TCP connection conn into the pieces of guest
// memory (as Hvf.disk_copy takes them), in order, zeros where they run out.
// The hold stays: the NAT may send those bytes again until the guest
// acknowledges them (Hvf.tcp_release). The count copied.
Term hvf_net_copy_run(Env e, Term* f, IoWork* w) {
  static uint8_t* hva[HVF_MAX_IOVS];
  static u64      len[HVF_MAX_IOVS];
  HvfSock*        k   = hvf_sock((u32)f[0], 0);
  uint32_t        off = (u32)f[1];
  u64             nb;
  char*           b = io_cbuf(e, f[2], &nb, CID(Con));
  int             n = hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS);
  free(b);
  uint32_t have = k && k->rbuf && off < k->rlen ? k->rlen - off : 0, at = 0;
  for (int i = 0; i < n; i++) {
    u64 m = have - at < len[i] ? have - at : len[i];
    if (m) {
      memcpy(hva[i], k->rbuf + off + at, m);
    }
    memset(hva[i] + m, 0, len[i] - m);
    hvf_wrote(hva[i], len[i]);
    at += (uint32_t)m;
  }
  if (hvf_trace & 2) {
    fprintf(stderr, "[trace] tcp %u: %u bytes from %u of %u to the guest\n", (u32)f[0], at, off, k ? k->rlen : 0);
  }
  return (Term)at;
}

// Hvf.tcp_release(conn) -> U32: the guest acknowledged all the host held for
// the connection: the hold empties and Hvf.tcp_fill reads on.
Term hvf_tcp_release_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (k && k->rbuf) {
    k->rlen = 0;
    (void)!write(k->wake[1], "x", 1);
  }
  return (Term)0;
}

// Staged transmit data: TCP payloads copied out of guest memory when the
// guest hands a segment over (Hvf.stage), sent or freed later on the NAT's
// word (Hvf.tcp_send_staged, Hvf.stage_drop).
#define HVF_STAGES 4096
static struct {
  uint8_t* buf;
  uint32_t len;
} hvf_stages[HVF_STAGES];
static uint32_t hvf_stage_next;

// Hvf.stage(iovs) -> U32: copies the pieces of guest memory, in order, into
// a new slot; the slot, or 0xFFFFFFFF.
Term hvf_stage_run(Env e, Term* f, IoWork* w) {
  static uint8_t* hva[HVF_MAX_IOVS];
  static u64      len[HVF_MAX_IOVS];
  u64             nb;
  char*           b = io_cbuf(e, f[0], &nb, CID(Con));
  int             n = hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS);
  free(b);
  if (n < 0) {
    return (Term)HVF_ERR;
  }
  u64 total = 0;
  for (int i = 0; i < n; i++) {
    total += len[i];
  }
  for (uint32_t tries = 0; tries < HVF_STAGES; tries++) {
    uint32_t s = hvf_stage_next++ % HVF_STAGES;
    if (hvf_stages[s].buf == NULL) {
      uint8_t* p = io_mem(malloc(total ? total : 1));
      u64 at = 0;
      for (int i = 0; i < n; at += len[i], i++) {
        memcpy(p + at, hva[i], len[i]);
      }
      hvf_stages[s].buf = p;
      hvf_stages[s].len = (uint32_t)total;
      if (hvf_trace & 4) {
        fprintf(stderr, "[trace] stage %u: %llu bytes in %d pieces\n", s, (unsigned long long)total, n);
      }
      return (Term)s;
    }
  }
  return (Term)HVF_ERR;
}

static void hvf_stage_free(uint32_t s) {
  if (s < HVF_STAGES) {
    free(hvf_stages[s].buf);
    hvf_stages[s].buf = NULL;
  }
}

// Hvf.stage_drop(slot) -> U32: frees a slot unsent.
Term hvf_stage_drop_run(Env e, Term* f, IoWork* w) {
  hvf_stage_free((u32)f[0]);
  return (Term)0;
}

// Sends what the socket takes of the pending bytes; 0, or an errno (not
// EAGAIN: the socket is full).
static int hvf_wsend(HvfSock* k) {
  while (k->woff < k->wlen) {
    ssize_t m = send(k->fd, k->wbuf + k->woff, k->wlen - k->woff, HVF_NOSIG);
    if (m > 0) {
      k->woff += (u64)m;
      hvf_wtotal -= (u64)m;
      k->wlast = io_tick();
    } else if (m < 0 && errno == EINTR) {
      continue;
    } else if (m < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      return 0;
    } else {
      return m < 0 ? errno : EPIPE;
    }
  }
  hvf_wdrop(k);
  return 0;
}

// Keeps n bytes after the pending ones.
static void hvf_wkeep(HvfSock* k, const uint8_t* p, u64 n) {
  if (k->wlen + n > k->wsize) {
    u64 have = hvf_wpend(k);
    if (k->woff) {
      memmove(k->wbuf, k->wbuf + k->woff, have);
      k->woff = 0;
      k->wlen = have;
    }
    if (have + n > k->wsize) {
      u64 size = k->wsize ? k->wsize : 65536;
      while (size < have + n) {
        size *= 2;
      }
      k->wbuf  = io_mem(realloc(k->wbuf, size));
      k->wsize = size;
    }
  }
  memcpy(k->wbuf + k->wlen, p, n);
  k->wlen += n;
  hvf_wtotal += n;
}

// Sends n bytes of guest data on a NAT connection without waiting: what the
// socket does not take waits, after anything already pending. 1 when a
// flusher must start (Hvf.tcp_flush), else 0. Data after a close or a reset
// is dropped; a failed socket drops it too (its reader sees the failure).
static u32 hvf_nat_send(HvfSock* k, const uint8_t* buf, u64 n) {
  if (k->wclose || k->wreset) {
    return 0;
  }
  u64 at = 0;
  if (hvf_wpend(k) == 0) {
    while (at < n) {
      ssize_t m = send(k->fd, buf + at, n - at, HVF_NOSIG);
      if (m > 0) {
        at += (u64)m;
      } else if (m < 0 && errno == EINTR) {
        continue;
      } else if (m < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        break;
      } else {
        return 0;
      }
    }
    if (at == n) {
      return 0;
    }
    k->wlast = io_tick();
  }
  // what is past the limits Bend decides from the answer (Flush.over), and
  // tells the host (Hvf.tcp_over)
  hvf_wkeep(k, buf + at, n - at);
  if (k->flushing) {
    return 0;
  }
  k->flushing = 1;
  return 1;
}

// What a send answers: [1 when a flusher must start, else 0; the
// connection's pending bytes; all connections' pending bytes (each hi, lo)].
static Term hvf_sent(Env e, u32 start, HvfSock* k) {
  u64      p     = k ? hvf_wpend(k) : 0;
  uint32_t ws[5] = {start, (uint32_t)(p >> 32), (uint32_t)p, (uint32_t)(hvf_wtotal >> 32), (uint32_t)hvf_wtotal};
  return hvf_words(e, ws, 5);
}

// Hvf.tcp_send_staged(conn, slot) -> List<U32>: sends a slot's bytes on a
// NAT connection as hvf_nat_send does and frees it (hvf_sent).
Term hvf_tcp_send_staged_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  u32      s = (u32)f[1];
  u32      r = !k || s >= HVF_STAGES || !hvf_stages[s].buf ? 0 : hvf_nat_send(k, hvf_stages[s].buf, hvf_stages[s].len);
  hvf_stage_free(s);
  return hvf_sent(e, r, k);
}

// A NAT connection's flusher. src/net/flush.bend decides what it does
// (Flush.decide); the host sends what the socket takes and answers what it
// sees, then carries out the decision (Hvf.tcp_flush_act).

// What the flusher sees, after sending what the socket takes: [err, over,
// pending, total, idle ns (each hi, lo), closing, overdue, shut].
static Term hvf_tcp_facts(Env e, HvfSock* k) {
  int      err  = k->wreset ? 0 : hvf_wsend(k);
  u64      now  = io_tick();
  u64      pend = hvf_wpend(k);
  u64      idle = pend ? now - k->wlast : 0;
  uint32_t ws[11] = {(uint32_t)(err != 0), k->wreset, (uint32_t)(pend >> 32), (uint32_t)pend,
                     (uint32_t)(hvf_wtotal >> 32), (uint32_t)hvf_wtotal, (uint32_t)(idle >> 32), (uint32_t)idle,
                     k->wclose, (uint32_t)(k->wclose && now >= k->wdead), k->wshut};
  return hvf_words(e, ws, 11);
}

static Term hvf_tcp_flush_more(Env e, IoWork* w) {
  HvfSock* k = hvf_sock_at(w);
  if (hvf_sock_woke(k)) {
    return term_pak(CID(Nil), 0);
  }
  return hvf_tcp_facts(e, k);
}

// Hvf.tcp_flush(conn, park) -> List<U32>: the flusher of a NAT connection
// (started when Hvf.nat_send or Hvf.tcp_send_staged answers 1). With park
// and data pending, it first waits until the socket takes more (or the
// tick, or the stall time is up); then it sends what the socket takes and
// answers the facts (hvf_tcp_facts); [] once the socket is gone.
Term hvf_tcp_flush_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (!k) {
    return term_pak(CID(Nil), 0);
  }
  w->made = (intptr_t)(k - hvf_socks);
  if ((u32)f[1] && hvf_wpend(k)) {
    u64 now   = io_tick();
    u64 until = k->wlast + HVF_WSTALL < now + HVF_WTICK ? k->wlast + HVF_WSTALL : now + HVF_WTICK;
    k->parked++;
    return io_wait_on(w, k->fd, POLLOUT, until, hvf_tcp_flush_more);
  }
  return hvf_tcp_facts(e, k);
}

// Hvf.tcp_flush_act(conn, act) -> U32: what Flush.decide chose. 0: the
// flusher ends; 1: the socket is reset (SO_LINGER 0) and freed; 2: the
// closed connection is freed; 3: its write side shuts down. Ending and
// freeing answer 1 instead (and do nothing) when guest data arrived since
// the facts: the flusher goes on. Else 0.
Term hvf_tcp_flush_act_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (!k) {
    return (Term)0;
  }
  switch ((u32)f[1]) {
    case 0:
      if (hvf_wpend(k)) {
        return (Term)1;
      }
      k->flushing = 0;
      return (Term)0;
    case 1: {
      if (hvf_trace & 2) {
        fprintf(stderr, "[trace] tcp %u: reset (%llu pending)\n", k->key, (unsigned long long)hvf_wpend(k));
      }
      struct linger l = {1, 0};
      setsockopt(k->fd, SOL_SOCKET, SO_LINGER, &l, sizeof l);
      hvf_wdrop(k);
      k->flushing = 0;
      hvf_sock_free(k);
      return (Term)0;
    }
    case 2:
      if (hvf_wpend(k)) {
        return (Term)1;
      }
      k->flushing = 0;
      hvf_sock_free(k);
      return (Term)0;
    case 3:
      k->wshut = 0;
      shutdown(k->fd, SHUT_WR);
      return (Term)0;
  }
  return (Term)0;
}

// Hvf.net_holds() -> List<U32>: for each TCP connection holding data for the
// guest, [conn, bytes held, parked] (the control socket's net command).
Term hvf_net_holds_run(Env e, Term* f, IoWork* w) {
  uint32_t ws[4 * 64];
  int      n = 0;
  for (int i = 0; i < HVF_MAX_SOCKS && n + 3 <= 64 * 4; i++) {
    HvfSock* k = &hvf_socks[i];
    if (k->used && !k->udp && k->rbuf) {
      ws[n++] = k->key;
      ws[n++] = k->rlen;
      ws[n++] = (uint32_t)k->parked;
    }
  }
  return hvf_words(e, ws, (u64)n);
}

// Hvf.nat_send(conn, bytes) -> U32: sends guest data on a NAT connection
// as hvf_nat_send does: 1 when a flusher must start (Hvf.tcp_flush), else 0.
Term hvf_nat_send_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  u64      n;
  char*    buf = io_cbuf(e, f[1], &n, CID(Con));
  u32      r   = !k || !buf ? 0 : hvf_nat_send(k, (const uint8_t*)buf, n);
  free(buf);
  return hvf_sent(e, r, k);
}

// Hvf.tcp_over(conn) -> U32: a send left the connection past the limits
// (Flush.over): what it holds is dropped and its flusher resets it; 1 when a
// flusher must start, else 0.
Term hvf_tcp_over_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (!k) {
    return (Term)0;
  }
  k->wreset = 1;
  hvf_wdrop(k);
  if (k->flushing) {
    return (Term)0;
  }
  k->flushing = 1;
  return (Term)1;
}

// Hvf.tcp_shutdown(conn) -> U32: no more data from the guest (once what is
// pending is out).
Term hvf_tcp_shutdown_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (k && hvf_wpend(k)) {
    k->wshut = 1;
    return (Term)0;
  }
  return (Term)(k && shutdown(k->fd, SHUT_WR) == 0 ? 0 : HVF_ERR);
}

// Resets k's socket at once: what is pending is dropped (SO_LINGER 0).
static void hvf_tcp_reset(HvfSock* k) {
  struct linger l = {1, 0};
  setsockopt(k->fd, SOL_SOCKET, SO_LINGER, &l, sizeof l);
  hvf_wdrop(k);
  hvf_sock_free(k);
}

// How many closed connections still send what is pending.
static int hvf_wlingering(void) {
  int n = 0;
  for (int i = 0; i < HVF_MAX_SOCKS; i++) {
    if (hvf_socks[i].used && !hvf_socks[i].closing && !hvf_socks[i].udp && hvf_socks[i].wclose) {
      n++;
    }
  }
  return n;
}

// Hvf.tcp_close_facts(conn) -> List<U32>: [1 when guest data is still
// pending (and not to be dropped), closes already lingering]; src/net/flush.bend
// (Flush.close) decides what Hvf.tcp_close does.
Term hvf_tcp_close_facts_run(Env e, Term* f, IoWork* w) {
  HvfSock* k     = hvf_sock((u32)f[0], 0);
  uint32_t ws[2] = {(uint32_t)(k && hvf_wpend(k) && !k->wreset), (uint32_t)hvf_wlingering()};
  return hvf_words(e, ws, 2);
}

// Hvf.tcp_close(conn, how) -> U32: 0 closes now; 1 closes once what is
// pending is out (the flusher closes it; reading stops at once), within
// HVF_WLINGER; 2 resets it. 0.
Term hvf_tcp_close_run(Env e, Term* f, IoWork* w) {
  HvfSock* k   = hvf_sock((u32)f[0], 0);
  u32      how = (u32)f[1];
  if (!k) {
    return (Term)0;
  }
  if (how == 2) {
    hvf_tcp_reset(k);
  } else if (how == 1 && hvf_wpend(k)) {
    k->wclose = 1;
    k->wdead  = io_tick() + HVF_WLINGER;
    shutdown(k->fd, SHUT_RD);
    if (k->wake[1] >= 0) {
      (void)!write(k->wake[1], "x", 1);
    }
  } else {
    hvf_sock_free(k);
  }
  return (Term)0;
}

// Hvf.tcp_abort(conn) -> U32: the guest reset the connection: its socket is
// reset at once, what is pending dropped.
Term hvf_tcp_abort_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 0);
  if (k) {
    hvf_tcp_reset(k);
  }
  return (Term)0;
}

static uint32_t hvf_udp_next;

// The UDP flow of guest port sport to host address ip:port, if open.
// Hvf.udp_flows() -> List<U32>: the open UDP flows, [id, guest port,
// address, port]* (Bend picks a datagram's: src/net/udpflow.bend, Udp.find).
Term hvf_udp_flows_run(Env e, Term* f, IoWork* w) {
  static uint32_t ws[4 * HVF_MAX_SOCKS];
  int             n = 0;
  for (int i = 0; i < HVF_MAX_SOCKS; i++) {
    HvfSock* k = &hvf_socks[i];
    if (k->used && k->udp && !k->closing) {
      ws[n++] = k->key;
      ws[n++] = k->uport;
      ws[n++] = k->uip;
      ws[n++] = k->urport;
    }
  }
  return hvf_words(e, ws, (u64)n);
}

// Hvf.udp_ages() -> List<U32>: every open UDP flow, [id, ns since a
// datagram crossed it (hi, lo)]*: src/net/udpflow.bend decides which one
// closes past the most (Udp.evict).
Term hvf_udp_ages_run(Env e, Term* f, IoWork* w) {
  static uint32_t ws[3 * HVF_MAX_SOCKS];
  u64             now = io_tick();
  int             n   = 0;
  for (int i = 0; i < HVF_MAX_SOCKS; i++) {
    HvfSock* k = &hvf_socks[i];
    if (k->used && k->udp && !k->closing) {
      u64 age = now - k->ulast;
      ws[n++] = k->key;
      ws[n++] = (uint32_t)(age >> 32);
      ws[n++] = (uint32_t)age;
    }
  }
  return hvf_words(e, ws, (u64)n);
}

// Hvf.udp_close(flow) -> U32: closes a UDP flow (its receiver ends). 0.
Term hvf_udp_close_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 1);
  if (k) {
    hvf_sock_free(k);
  }
  return (Term)0;
}

// Hvf.udp_send(sport, ip, port, bytes) -> U32: sends from the flow of guest
// port sport to ip:port, a socket connected to ip:port (so only ip:port
// answers it), opening it on first use: its flow number when it was opened
// (the caller starts its receiver, Hvf.udp_recv), 0 otherwise, 0xFFFFFFFF
// on failure.
Term hvf_udp_send_run(Env e, Term* f, IoWork* w) {
  u32   flow = (u32)f[0], sport = (u32)f[1], ip = (u32)f[2], port = (u32)f[3];
  u64   n;
  char* buf = io_cbuf(e, f[4], &n, CID(Con));
  if (!buf) {
    return (Term)HVF_ERR;
  }
  // Bend's choice (0: none); a flow that is not this one's is refused
  HvfSock* k = flow ? hvf_sock(flow, 1) : NULL;
  if (k && (k->uport != sport || k->uip != ip || k->urport != port)) {
    k = NULL;
  }
  u32      fresh = 0;
  if (!k) {
    int fd = hvf_fd_has(1) ? socket(AF_INET, SOCK_DGRAM, 0) : -1;
    if (fd < 0) {
      free(buf);
      return (Term)HVF_ERR;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    struct sockaddr_in a = hvf_addr(ip, port);
    if (connect(fd, (struct sockaddr*)&a, sizeof a) != 0) {
      close(fd);
      free(buf);
      return (Term)HVF_ERR;
    }
    do {
      fresh = ++hvf_udp_next;
    } while (fresh == 0 || fresh == HVF_ERR);
    k = hvf_sock_new(fresh, 1, fd, 1);
    if (!k) {
      close(fd);
      free(buf);
      return (Term)HVF_ERR;
    }
    k->uport  = sport;
    k->uip    = ip;
    k->urport = port;
  }
  ssize_t sent = send(k->fd, buf, n, HVF_NOSIG);
  free(buf);
  if (sent < 0 && !fresh && errno != EAGAIN && errno != ENOBUFS) {
    // the socket's route or source address is gone (a host network
    // change): the flow closes, the guest's next datagram opens a new one
    hvf_sock_free(k);
    return (Term)HVF_ERR;
  }
  k->ulast = io_tick();
  return (Term)fresh;
}

static Term hvf_udp_recv_more(Env e, IoWork* w) {
  HvfSock* k = hvf_sock_at(w);
  if (hvf_sock_woke(k)) {
    return term_pak(CID(Nil), 0);
  }
  char    buf[65536];
  ssize_t n   = recv(k->fd, buf, sizeof buf, 0);
  u64     now = io_tick();
  if (n < 0) {
    // nothing yet, or an ICMP error from the peer (a connected socket reports
    // it once): wait on, unless the flow has been idle too long
    if (now - k->ulast >= HVF_UDP_IDLE) {
      // idle: [0xFFFFFFFF, ns idle (hi, lo)]; Bend decides (Udp.idle) and
      // closes it (Hvf.udp_close)
      u64      idle  = now - k->ulast;
      uint32_t ws[3] = {HVF_ERR, (uint32_t)(idle >> 32), (uint32_t)idle};
      return hvf_words(e, ws, 3);
    }
    k->parked++;
    return io_wait_on(w, k->fd, POLLIN, k->ulast + HVF_UDP_IDLE, hvf_udp_recv_more);
  }
  k->ulast = now;
  // [ip, port, bytes...]
  Term xs = io_list(e, buf, (u64)n);
  xs = io_node(e, CID(Con), (Term)k->urport, xs);
  return io_node(e, CID(Con), (Term)k->uip, xs);
}

// Hvf.udp_recv(flow) -> List<U32>: parks until a datagram arrives on the
// flow: [ip, port, bytes...]; [0xFFFFFFFF, ns idle (hi, lo)] once no
// datagram crossed it for HVF_UDP_IDLE; [] once the flow is closed.
Term hvf_udp_recv_run(Env e, Term* f, IoWork* w) {
  HvfSock* k = hvf_sock((u32)f[0], 1);
  if (!k) {
    return term_pak(CID(Nil), 0);
  }
  w->made = (intptr_t)(k - hvf_socks);
  k->parked++;
  return io_wait_on(w, k->fd, POLLIN, k->ulast + HVF_UDP_IDLE, hvf_udp_recv_more);
}

// Shared directories (the host end of virtio-9p)
// ==============================================
//
// Paths from the guest are relative to a share root, components separated by
// "/", none empty, "." or ".." (src/fs/contain.bend vets them). An operation
// walks the directories from the share's open root without following any
// symlink (hvf_fs_at), and never follows one in the final component either,
// so it stays inside the share by construction.
// Answers are word lists (host/hvf.bend decodes them):
//   [0] ok   [1, errno]   [2, mode, uid, gid, nlink, size, ino, blocks, atime,
//   mtime, ctime (64-bit values as hi, lo)]   [3, bytes...]   [4, count]
//   [5, (ino hi, ino lo, type, name length, name bytes...)*]   [6, target...]
//   [7, bsize, blocks, bfree, bavail, files, ffree (64-bit as hi, lo)]

#include <dirent.h>
#ifdef __APPLE__
#include <sys/mount.h>
#else
#include <sys/vfs.h>
#endif
#include <limits.h>

#define HVF_MAX_SHARES 8
static char* hvf_shares[HVF_MAX_SHARES];
// Each share's root, open (Hvf.share_open): paths walk from it.
static int hvf_share_fd[HVF_MAX_SHARES];
static int   hvf_nshares;
// A read-only share (--share DIR,ro; Hvf.share_ro): Bend refuses every
// change first (src/fs/readonly.bend); hvf_fs_run refuses them again,
// beneath it, as with the memory-safety caps.
static int hvf_share_ro[HVF_MAX_SHARES];

// Hvf.share_ro(share) -> U32: marks a share read-only. 0, or 0xFFFFFFFF.
Term hvf_share_ro_run(Env e, Term* f, IoWork* w) {
  u32 sh = (u32)f[0];
  if (sh >= (u32)hvf_nshares) {
    return (Term)HVF_ERR;
  }
  hvf_share_ro[sh] = 1;
  return (Term)0;
}

// Hvf.share_open(path) -> U32: a share index, or 0xFFFFFFFF.
// A share's quota (0: none) and the bytes its files hold, approximately:
// summed once by Hvf.share_quota, then moved by the size each write,
// truncate, remove and rename changes. src/fs/quota.bend decides from them
// (Hvf.share_usage) whether a write may go on.
static uint64_t hvf_share_quota_b[HVF_MAX_SHARES];
static int64_t  hvf_share_used_b[HVF_MAX_SHARES];
static int64_t  hvf_walk_sum;
// A share's inode cap (0: none) and the entries it holds: counted once by
// Hvf.share_inodes, then moved by Hvf.share_inodes_add, which Bend calls
// with what each create or remove made or freed (src/fs/quota.bend).
static uint32_t hvf_share_inodes_cap[HVF_MAX_SHARES];
static int64_t  hvf_share_inodes_used[HVF_MAX_SHARES];
static int64_t  hvf_walk_count;

#include <ftw.h>
static int hvf_walk_one(const char* p, const struct stat* st, int flag, struct FTW* ftw) {
  if (flag == FTW_F && S_ISREG(st->st_mode)) {
    hvf_walk_sum += st->st_size;
  }
  if (ftw->level > 0) {
    hvf_walk_count++;
  }
  return 0;
}

static void hvf_share_add(u32 sh, int64_t d) {
  if (sh < HVF_MAX_SHARES && hvf_share_quota_b[sh]) {
    hvf_share_used_b[sh] += d;
    if (hvf_share_used_b[sh] < 0) {
      hvf_share_used_b[sh] = 0;
    }
  }
}

Term hvf_share_open_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  char* real = realpath(path, NULL);
  free(path);
  if (!real || hvf_nshares >= HVF_MAX_SHARES) {
    free(real);
    return (Term)HVF_ERR;
  }
  int rfd = open(real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (rfd < 0) {
    free(real);
    return (Term)HVF_ERR;
  }
  hvf_share_fd[hvf_nshares] = rfd;
  hvf_shares[hvf_nshares]   = real;
  return (Term)(u32)hvf_nshares++;
}

// Linux metadata on a share marked meta (src/fs/meta.bend decides all of
// it): Bend reads each directory's .bend-meta, parses it and loads its
// records here, by the directory's guest path: each record's guest name,
// its host name and its line as written (Bend parses the line again when
// it needs it). C keeps the tables and finds names in them, nothing more.
// A directory without .bend-meta is loaded plain: names are themselves.
typedef struct {
  char *name, *host, *line;
  u32   nlen, hlen, llen;
} HvfMetaRec;
typedef struct HvfMetaDir {
  u32                sh, plain, n;
  char*              gdir;
  HvfMetaRec*        recs;
  struct HvfMetaDir* next;
} HvfMetaDir;
#define HVF_META_BUCKETS 4096
static HvfMetaDir*     hvf_meta[HVF_META_BUCKETS];
static pthread_mutex_t hvf_meta_mu = PTHREAD_MUTEX_INITIALIZER;

static u32 hvf_meta_hash(u32 sh, const char* p, size_t n) {
  uint32_t h = 2166136261u ^ sh;
  for (size_t i = 0; i < n; i++) {
    h = (h ^ (uint8_t)p[i]) * 16777619u;
  }
  return h % HVF_META_BUCKETS;
}

static HvfMetaDir* hvf_meta_dir(u32 sh, const char* p, size_t n) {
  for (HvfMetaDir* d = hvf_meta[hvf_meta_hash(sh, p, n)]; d; d = d->next) {
    if (d->sh == sh && strlen(d->gdir) == n && !memcmp(d->gdir, p, n)) {
      return d;
    }
  }
  return NULL;
}

// Words as bytes: a length then that many words, each a byte.
static char* hvf_meta_str(const uint32_t* w, u64 nw, u64* at, u32* len) {
  if (*at >= nw) {
    return NULL;
  }
  u32 n = w[(*at)++];
  if (n > nw - *at) {
    return NULL;
  }
  char* s = io_mem(malloc((size_t)n + 1));
  for (u32 i = 0; i < n; i++) {
    s[i] = (char)w[*at + i];
  }
  s[n] = 0;
  *at += n;
  *len = n;
  return s;
}

// Hvf.meta_load(share, gdir, words) -> U32: the records of the directory at
// guest path gdir: [plain, n, then n times name, host, line (each a length
// and its bytes)]. A table loaded again replaces nothing (the share is
// read-only). 0, or 0xFFFFFFFF on malformed words.
Term hvf_meta_load_run(Env e, Term* f, IoWork* w) {
  u32       sh = (u32)f[0];
  u64       gn, nw, at = 0;
  char*     gdir  = io_cstr(e, f[1], &gn);
  uint32_t* ws    = hvf_u32s(e, f[2], &nw);
  u32       plain = nw > 0 ? ws[at++] : 1, n = nw > 1 ? ws[at++] : 0;
  int       bad   = nw < 2 || n > nw;
  HvfMetaRec* recs = io_mem(calloc(n ? n : 1, sizeof *recs));
  for (u32 i = 0; i < n && !bad; i++) {
    recs[i].name = hvf_meta_str(ws, nw, &at, &recs[i].nlen);
    recs[i].host = hvf_meta_str(ws, nw, &at, &recs[i].hlen);
    recs[i].line = hvf_meta_str(ws, nw, &at, &recs[i].llen);
    bad          = !recs[i].name || !recs[i].host || !recs[i].line;
  }
  free(ws);
  pthread_mutex_lock(&hvf_meta_mu);
  if (bad || hvf_meta_dir(sh, gdir, gn)) {
    pthread_mutex_unlock(&hvf_meta_mu);
    for (u32 i = 0; i < n; i++) {
      free(recs[i].name);
      free(recs[i].host);
      free(recs[i].line);
    }
    free(recs);
    free(gdir);
    return (Term)(bad ? HVF_ERR : 0);
  }
  HvfMetaDir* d = io_mem(calloc(1, sizeof *d));
  *d            = (HvfMetaDir){sh, plain, n, gdir, recs, NULL};
  u32 b         = hvf_meta_hash(sh, gdir, gn);
  d->next       = hvf_meta[b];
  hvf_meta[b]   = d;
  pthread_mutex_unlock(&hvf_meta_mu);
  return (Term)0;
}

static HvfMetaRec* hvf_meta_find(HvfMetaDir* d, const char* name, size_t n) {
  for (u32 i = 0; i < d->n; i++) {
    if (d->recs[i].nlen == n && !memcmp(d->recs[i].name, name, n)) {
      return &d->recs[i];
    }
  }
  return NULL;
}

typedef struct {
  uint32_t* w;
  u64       n, cap;
} HvfMw;

static void hvf_mw(HvfMw* m, uint32_t x) {
  if (m->n == m->cap) {
    m->cap = m->cap ? m->cap * 2 : 256;
    m->w   = io_mem(realloc(m->w, m->cap * sizeof *m->w));
  }
  m->w[m->n++] = x;
}

static void hvf_mw_str(HvfMw* m, const char* s, size_t n) {
  hvf_mw(m, (uint32_t)n);
  for (size_t i = 0; i < n; i++) {
    hvf_mw(m, (uint8_t)s[i]);
  }
}

// Hvf.meta_resolve(share, gpath) -> List<U32>: gpath's host path, through
// the loaded tables: [0, host path, its record's line (a length of
// 0xFFFFFFFF: none)]; [1, k, host path of the directory] when the
// directory of gpath's first k components has no table yet (Bend loads it
// and asks again); [2] when a name is not among a table's records.
Term hvf_meta_resolve_run(Env e, Term* f, IoWork* w) {
  u32   sh = (u32)f[0];
  u64   n;
  char* g  = io_cstr(e, f[1], &n);
  HvfMw out = {0}, host = {0};
  char  hostp[PATH_MAX];
  size_t hl = 0, k = 0, start = 0;
  HvfMetaRec* rec = NULL;
  int   done = 0;
  hostp[0] = 0;
  pthread_mutex_lock(&hvf_meta_mu);
  while (!done && start <= n && n > 0) {
    size_t end = start;
    while (end < n && g[end] != '/') {
      end++;
    }
    HvfMetaDir* d = hvf_meta_dir(sh, g, start ? start - 1 : 0);
    if (!d) {
      hvf_mw(&out, 1);
      hvf_mw(&out, (uint32_t)k);
      hvf_mw_str(&out, hostp, hl);
      done = 2;
      break;
    }
    const char* hn  = g + start;
    size_t      hnl = end - start;
    rec             = NULL;
    if (!d->plain) {
      rec = hvf_meta_find(d, g + start, end - start);
      if (!rec) {
        hvf_mw(&out, 2);
        done = 2;
        break;
      }
      hn  = rec->host;
      hnl = rec->hlen;
    }
    if (hl + hnl + 2 >= sizeof hostp) {
      hvf_mw(&out, 2);
      done = 2;
      break;
    }
    if (hl) {
      hostp[hl++] = '/';
    }
    memcpy(hostp + hl, hn, hnl);
    hl += hnl;
    hostp[hl] = 0;
    k++;
    if (end >= n) {
      break;
    }
    start = end + 1;
  }
  if (!done) {
    hvf_mw(&out, 0);
    hvf_mw_str(&out, hostp, hl);
    if (rec) {
      hvf_mw_str(&out, rec->line, rec->llen);
    } else {
      hvf_mw(&out, 0xFFFFFFFFu);
    }
  }
  pthread_mutex_unlock(&hvf_meta_mu);
  free(g);
  free(host.w);
  Term t = hvf_words(e, out.w, out.n);
  free(out.w);
  return t;
}

// Hvf.meta_list(share, gdir, from, max) -> List<U32>: the table of the
// directory at guest path gdir: [0] when none is loaded, else [1, plain,
// n, then the records from index from on, at most max of them, each its
// name and line (each a length and its bytes)].
Term hvf_meta_list_run(Env e, Term* f, IoWork* w) {
  u32   sh = (u32)f[0];
  u64   n;
  char* g  = io_cstr(e, f[1], &n);
  HvfMw out = {0};
  pthread_mutex_lock(&hvf_meta_mu);
  HvfMetaDir* d = hvf_meta_dir(sh, g, n);
  if (!d) {
    hvf_mw(&out, 0);
  } else {
    u32 from = (u32)f[2], max = (u32)f[3];
    hvf_mw(&out, 1);
    hvf_mw(&out, d->plain);
    hvf_mw(&out, d->n);
    for (u32 i = from; i < d->n && i - from < max; i++) {
      hvf_mw_str(&out, d->recs[i].name, d->recs[i].nlen);
      hvf_mw_str(&out, d->recs[i].line, d->recs[i].llen);
    }
  }
  pthread_mutex_unlock(&hvf_meta_mu);
  free(g);
  Term t = hvf_words(e, out.w, out.n);
  free(out.w);
  return t;
}

// Walks rel's directories from the share's root, never through a symlink:
// each component opens O_DIRECTORY | O_NOFOLLOW, so the walk stays inside
// the share by construction. The names are Bend's to vet (src/fs/contain.bend,
// Share.rel_ok: no empty part, no "." or ".."). Answers the directory that
// holds rel's last component (*dfd; hvf_fs_unat closes it) and that
// component (*leaf, inside buf; "." for the root). 0, or an errno.
static int hvf_fs_at(u32 sh, const char* rel, char* buf, int* dfd, const char** leaf) {
  int cur = hvf_share_fd[sh];
  *dfd    = cur;
  *leaf   = ".";
  if (rel[0] == 0) {
    return 0;
  }
  int k = snprintf(buf, PATH_MAX, "%s", rel);
  if (k < 0 || k >= PATH_MAX) {
    return ENAMETOOLONG;
  }
  char* p = buf;
  for (;;) {
    char* slash = strchr(p, '/');
    if (!slash) {
      *dfd  = cur;
      *leaf = p;
      return 0;
    }
    *slash  = 0;
    int nfd = openat(cur, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int err = nfd < 0 ? errno : 0;
    if (cur != hvf_share_fd[sh]) {
      close(cur);
    }
    if (nfd < 0) {
      *dfd = -1;
      return err;
    }
    cur = nfd;
    p   = slash + 1;
  }
}

static void hvf_fs_unat(u32 sh, int dfd) {
  if (dfd >= 0 && sh < HVF_MAX_SHARES && dfd != hvf_share_fd[sh]) {
    close(dfd);
  }
}

// The size of the regular file leaf in dfd (0 for anything else, or none).
static int64_t hvf_lsizeat(int dfd, const char* leaf) {
  struct stat st;
  return dfd >= 0 && fstatat(dfd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) ? (int64_t)st.st_size : 0;
}

// Open files for reads and writes, by share, relative path and direction:
// resolving and opening a path costs more than moving a 512 KiB block, and a
// guest reads a file in many requests. An entry stays bound to the file it
// opened. Bend decides (src/host/fdcache.bend): which operations empty the
// share's entries first (Fdc.invalidates: the op word's bit 256), and which
// slot a newly opened file takes (Fdc.victim, from Hvf.fdc_stamps, then
// Hvf.fdc_put). C finds an entry by its key and keeps the descriptors.
#define HVF_FDC 16
typedef struct {
  int      fd, wr;
  u32      sh;
  uint64_t used;
  char     rel[PATH_MAX];
} HvfFdc;
static HvfFdc   hvf_fdc[HVF_FDC];
static HvfFdc   hvf_fdc_new; // opened by the last operation, until Hvf.fdc_put places it
static uint64_t hvf_fdc_tick;

static int hvf_fdc_find(u32 sh, const char* rel, int wr) {
  for (int i = 0; i < HVF_FDC; i++) {
    HvfFdc* c = &hvf_fdc[i];
    if (c->used && c->sh == sh && c->wr == wr && !strcmp(c->rel, rel)) {
      c->used = ++hvf_fdc_tick;
      return c->fd;
    }
  }
  return -1;
}

// A file just opened waits for Bend's choice of slot (one at a time: an
// earlier one never placed closes).
static void hvf_fdc_hold(u32 sh, const char* rel, int wr, int fd) {
  if (hvf_fdc_new.used) {
    close(hvf_fdc_new.fd);
  }
  hvf_fdc_new.fd   = fd;
  hvf_fdc_new.wr   = wr;
  hvf_fdc_new.sh   = sh;
  hvf_fdc_new.used = 1;
  snprintf(hvf_fdc_new.rel, PATH_MAX, "%s", rel);
}

// Hvf.fdc_stamps() -> List<U32>: each slot's last use, [hi, lo] (0: empty).
Term hvf_fdc_stamps_run(Env e, Term* f, IoWork* w) {
  uint32_t ws[2 * HVF_FDC];
  for (int i = 0; i < HVF_FDC; i++) {
    ws[2 * i]     = (uint32_t)(hvf_fdc[i].used >> 32);
    ws[2 * i + 1] = (uint32_t)hvf_fdc[i].used;
  }
  return hvf_words(e, ws, 2 * HVF_FDC);
}

// Hvf.fdc_put(slot) -> U32: the file just opened takes the slot (Fdc.victim),
// closing the one it held. 0, or 0xFFFFFFFF (no such slot, or no new file).
Term hvf_fdc_put_run(Env e, Term* f, IoWork* w) {
  u32 i = (u32)f[0];
  if (i >= HVF_FDC || !hvf_fdc_new.used) {
    return (Term)HVF_ERR;
  }
  if (hvf_fdc[i].used) {
    close(hvf_fdc[i].fd);
  }
  hvf_fdc[i]      = hvf_fdc_new;
  hvf_fdc[i].used = ++hvf_fdc_tick;
  hvf_fdc_new.used = 0;
  return (Term)0;
}

static void hvf_fdc_flush(u32 sh) {
  if (hvf_fdc_new.used && hvf_fdc_new.sh == sh) {
    close(hvf_fdc_new.fd);
    hvf_fdc_new.used = 0;
  }
  for (int i = 0; i < HVF_FDC; i++) {
    if (hvf_fdc[i].used && hvf_fdc[i].sh == sh) {
      close(hvf_fdc[i].fd);
      hvf_fdc[i].used = 0;
    }
  }
}

// A path looked at (stat: every guest lookup, open and getattr) whose held
// file is no longer the one there (the host replaced or removed it) loses
// that file, so the next read opens the one there now, as a reopen would; a
// guest's open file keeps reading the file it opened until then. st: the
// path now (NULL: nothing there).
static void hvf_fdc_drop_one(HvfFdc* c, u32 sh, const char* rel, const struct stat* now) {
  struct stat held;
  if (c->used && c->sh == sh && !strcmp(c->rel, rel) &&
      (!now || fstat(c->fd, &held) != 0 || held.st_ino != now->st_ino || held.st_dev != now->st_dev)) {
    close(c->fd);
    c->used = 0;
  }
}

static void hvf_fdc_stale(u32 sh, const char* rel, const struct stat* now) {
  hvf_fdc_drop_one(&hvf_fdc_new, sh, rel, now);
  for (int i = 0; i < HVF_FDC; i++) {
    hvf_fdc_drop_one(&hvf_fdc[i], sh, rel, now);
  }
}

typedef struct {
  uint32_t* w;
  u64       n, cap;
} HvfWords;

static void hvf_w(HvfWords* b, uint32_t x) {
  if (b->n == b->cap) {
    b->cap = b->cap ? b->cap * 2 : 64;
    b->w   = io_mem(realloc(b->w, b->cap * sizeof(uint32_t)));
  }
  b->w[b->n++] = x;
}

static void hvf_w64(HvfWords* b, uint64_t x) {
  hvf_w(b, (uint32_t)(x >> 32));
  hvf_w(b, (uint32_t)x);
}

static Term hvf_fs_done(Env e, HvfWords* b) {
  Term t = hvf_words(e, b->w, b->n);
  free(b->w);
  return t;
}

static Term hvf_fs_err(Env e, int err) {
  uint32_t ws[2] = {1, (uint32_t)err};
  return hvf_words(e, ws, 2);
}

static Term hvf_fs_ok(Env e) {
  uint32_t ok = 0;
  return hvf_words(e, &ok, 1);
}

// Hvf.fs(share, op, path, path2, a_hi, a_lo, b, bytes) -> List<U32>.
// op: 0 stat, 1 list (every entry, unordered: Bend orders and pages them), 2 read(offset a, len b),
// 3 write(offset a, bytes), 4 create(mode b), 5 mkdir(mode b),
// 6 remove(dir = b), 7 rename(to path2), 8 truncate(size a), 9 chmod(mode b),
// 10 symlink(target path2), 11 readlink, 12 statfs, 13 read from offset a
// into the pieces of guest memory bytes lists (as Hvf.disk_copy takes them),
// 14 write them at offset a: both answer the count moved, and no byte passes
// through Bend.
Term hvf_fs_run(Env e, Term* f, IoWork* w) {
  u32      sh = (u32)f[0], op = (u32)f[1] & 255, flush = (u32)f[1] & 256, opened = 0;
  u64      n1, n2, nb;
  char*    rel   = io_cstr(e, f[2], &n1);
  char*    rel2  = io_cstr(e, f[3], &n2);
  uint64_t a     = hvf_u64(f[4], f[5]);
  u32      b     = (u32)f[6];
  char*    bytes = io_cbuf(e, f[7], &nb, CID(Con));
  char     path[PATH_MAX], path2[PATH_MAX];
  HvfWords out   = {0};
  Term     res;
  // reads and writes reuse an open file (hvf_fdc) and skip resolving
  int      io    = op == 2 || op == 3 || op == 13 || op == 14;
  int      wr    = op == 3 || op == 14;
  int      fd    = io && sh < (u32)hvf_nshares ? hvf_fdc_find(sh, rel, wr) : -1;
  int      dfd = -1, dfd2 = -1;
  const char *leaf = ".", *leaf2 = ".";
  // a read-only share changes nothing: write, create, mkdir, remove,
  // rename, truncate, chmod, symlink, write from guest memory
  int      ro    = sh < (u32)hvf_nshares && hvf_share_ro[sh] && op != 0 && op != 1 && op != 2 && op != 11 && op != 12 && op != 13;
  int      err   = sh >= (u32)hvf_nshares ? EINVAL : ro ? EROFS : fd >= 0 ? 0 : hvf_fs_at(sh, rel, path, &dfd, &leaf);
  if (!err && flush) {
    hvf_fdc_flush(sh);
  }
  if (!err && io && fd < 0) {
    // a regular file only: a FIFO or a device in the share must not block
    // or reach the VMM
    struct stat st = {0};
    fd = openat(dfd, leaf, (wr ? O_WRONLY : O_RDONLY) | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
      err = errno;
    } else if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
      err = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
      close(fd);
      fd = -1;
    } else {
      hvf_fdc_hold(sh, rel, wr, fd);
      opened = 1;
    }
  }
  if (!err && (op == 7)) {
    err = hvf_fs_at(sh, rel2, path2, &dfd2, &leaf2);
  }
  if (err) {
    res = hvf_fs_err(e, err);
  } else if (op == 0) {
    struct stat st;
    if (fstatat(dfd, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      res = hvf_fs_err(e, errno);
      hvf_fdc_stale(sh, rel, NULL);
    } else {
      hvf_fdc_stale(sh, rel, &st);
      hvf_w(&out, 2);
      hvf_w(&out, st.st_mode);
      hvf_w(&out, st.st_uid);
      hvf_w(&out, st.st_gid);
      hvf_w(&out, (uint32_t)st.st_nlink);
      hvf_w64(&out, (uint64_t)st.st_size);
      hvf_w64(&out, (uint64_t)st.st_ino);
      hvf_w64(&out, (uint64_t)st.st_blocks);
      hvf_w64(&out, (uint64_t)HVF_ATIME(st));
      hvf_w64(&out, (uint64_t)HVF_MTIME(st));
      hvf_w64(&out, (uint64_t)HVF_CTIME(st));
      res = hvf_fs_done(e, &out);
    }
  } else if (op == 1) {
    // never through a symlink (O_NOFOLLOW), and the entries are looked at
    // where they are (fstatat), not through a path
    int  lfd = openat(dfd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR* d   = lfd >= 0 ? fdopendir(lfd) : NULL;
    if (!d) {
      res = hvf_fs_err(e, errno);
      if (lfd >= 0) {
        close(lfd);
      }
    } else {
      char**         names = NULL;
      size_t         cnt = 0, cap = 0;
      struct dirent* de;
      while ((de = readdir(d))) {
        if (cnt == cap) {
          cap   = cap ? cap * 2 : 32;
          names = io_mem(realloc(names, cap * sizeof(char*)));
        }
        names[cnt++] = strdup(de->d_name);
      }
      // every entry, as the file system keeps them ("." and ".." too):
      // src/fs/entry.bend says which the guest sees and as what,
      // src/fs/listing.bend orders and pages them
      hvf_w(&out, 5);
      for (size_t i = 0; i < cnt; i++) {
        struct stat st;
        int         ok = fstatat(dirfd(d), names[i], &st, AT_SYMLINK_NOFOLLOW) == 0;
        hvf_w64(&out, ok ? (uint64_t)st.st_ino : 0);
        hvf_w(&out, ok ? ((uint32_t)st.st_mode >> 12) & 15 : 0); // the file type: Entry.kind
        size_t len = strlen(names[i]);
        hvf_w(&out, (uint32_t)len);
        for (size_t j = 0; j < len; j++) {
          hvf_w(&out, (uint8_t)names[i][j]);
        }
      }
      closedir(d);
      for (size_t i = 0; i < cnt; i++) {
        free(names[i]);
      }
      free(names);
      res = hvf_fs_done(e, &out);
    }
  } else if (op == 2 || op == 3) {
    if (op == 2) {
      char*   buf = io_mem(malloc(b ? b : 1));
      ssize_t k   = pread(fd, buf, b, (off_t)a);
      if (k < 0) {
        res = hvf_fs_err(e, errno);
      } else {
        hvf_w(&out, opened ? 8 : 3);
        for (ssize_t i = 0; i < k; i++) {
          hvf_w(&out, (uint8_t)buf[i]);
        }
        res = hvf_fs_done(e, &out);
      }
      free(buf);
    } else {
      struct stat b0, b1;
      int         acc = hvf_share_quota_b[sh] && fstat(fd, &b0) == 0;
      ssize_t     k   = bytes ? pwrite(fd, bytes, nb, (off_t)a) : -1;
      if (acc && fstat(fd, &b1) == 0) {
        hvf_share_add(sh, (int64_t)b1.st_size - (int64_t)b0.st_size);
      }
      if (k < 0) {
        res = hvf_fs_err(e, bytes ? errno : EINVAL);
      } else {
        uint32_t ws[2] = {opened ? 9 : 4, (uint32_t)k};
        res = hvf_words(e, ws, 2);
      }
    }
  } else if (op == 13 || op == 14) {
    static uint8_t* hva[HVF_MAX_IOVS];
    static u64      len[HVF_MAX_IOVS];
    int             n = hvf_iovs(bytes, nb, hva, len, HVF_MAX_IOVS);
    if (n < 0) {
      res = hvf_fs_err(e, EFAULT);
    } else {
      struct stat b0, b1;
      int         acc = op == 14 && hvf_share_quota_b[sh] && fstat(fd, &b0) == 0;
      int64_t     k   = hvf_iov_io(fd, op == 14, (off_t)a, hva, len, n, 0, NULL);
      if (acc && fstat(fd, &b1) == 0) {
        hvf_share_add(sh, (int64_t)b1.st_size - (int64_t)b0.st_size);
      }
      if (hvf_trace & 8) {
        fprintf(stderr, "[trace] 9p %s %s at %llu: %lld bytes in %d pieces\n", op == 14 ? "write" : "read", rel,
                (unsigned long long)a, (long long)k, n);
      }
      if (k < 0) {
        res = hvf_fs_err(e, errno);
      } else {
        uint32_t ws[2] = {opened ? 9 : 4, (uint32_t)k};
        res = hvf_words(e, ws, 2);
      }
    }
  } else if (op == 4) {
    int fd = openat(dfd, leaf, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, b /* Entry.perm */);
    res = fd < 0 ? hvf_fs_err(e, errno) : (close(fd), hvf_fs_ok(e));
  } else if (op == 5) {
    res = mkdirat(dfd, leaf, b /* Entry.perm */) != 0 ? hvf_fs_err(e, errno) : hvf_fs_ok(e);
  } else if (op == 6) {
    int64_t was = b ? 0 : hvf_lsizeat(dfd, leaf);
    res         = unlinkat(dfd, leaf, b ? AT_REMOVEDIR : 0) != 0 ? hvf_fs_err(e, errno) : (hvf_share_add(sh, -was), hvf_fs_ok(e));
  } else if (op == 7) {
    int64_t over = hvf_lsizeat(dfd2, leaf2);
    res          = renameat(dfd, leaf, dfd2, leaf2) != 0 ? hvf_fs_err(e, errno) : (hvf_share_add(sh, -over), hvf_fs_ok(e));
  } else if (op == 8) {
    int t = openat(dfd, leaf, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int64_t was = hvf_lsizeat(dfd, leaf);
    res         = t < 0 || ftruncate(t, (off_t)a) != 0 ? hvf_fs_err(e, errno) : (hvf_share_add(sh, (int64_t)a - was), hvf_fs_ok(e));
    if (t >= 0) {
      close(t);
    }
  } else if (op == 9) {
    res = fchmodat(dfd, leaf, b /* Entry.perm */, AT_SYMLINK_NOFOLLOW) != 0 ? hvf_fs_err(e, errno) : hvf_fs_ok(e);
  } else if (op == 10) {
    res = symlinkat(rel2, dfd, leaf) != 0 ? hvf_fs_err(e, errno) : hvf_fs_ok(e);
  } else if (op == 11) {
    char    buf[PATH_MAX];
    ssize_t k = readlinkat(dfd, leaf, buf, sizeof buf);
    if (k < 0) {
      res = hvf_fs_err(e, errno);
    } else {
      hvf_w(&out, 6);
      for (ssize_t i = 0; i < k; i++) {
        hvf_w(&out, (uint8_t)buf[i]);
      }
      res = hvf_fs_done(e, &out);
    }
  } else if (op == 12) {
    struct statfs sf;
    if (statfs(hvf_shares[sh], &sf) != 0) {
      res = hvf_fs_err(e, errno);
    } else {
      hvf_w(&out, 7);
      hvf_w(&out, (uint32_t)sf.f_bsize);
      hvf_w64(&out, sf.f_blocks);
      hvf_w64(&out, sf.f_bfree);
      hvf_w64(&out, sf.f_bavail);
      hvf_w64(&out, sf.f_files);
      hvf_w64(&out, sf.f_ffree);
      res = hvf_fs_done(e, &out);
    }
  } else {
    res = hvf_fs_err(e, ENOSYS);
  }
  hvf_fs_unat(sh, dfd);
  hvf_fs_unat(sh, dfd2);
  free(rel);
  free(rel2);
  free(bytes);
  return res;
}

// Pause, snapshot and restore effects
// ===================================

static void hvf_kick_all(void) {
  for (int i = 0; i < HVF_MAX_CPUS; i++) {
    if (hvf_cpus[i].live && hvf_cpus[i].created) {
      vmb_kick(&hvf_cpus[i]);
    }
  }
}

// Hvf.pause() -> U32: stops every vCPU at its gate (asynchronous: poll
// Hvf.pause_state until no vCPU runs). 0, or 1 if it was already paused.
Term hvf_pause_run(Env e, Term* f, IoWork* w) {
  pthread_mutex_lock(&hvf_gate_mu);
  int was = hvf_paused;
  if (!was) {
    hvf_paused = 1;
    hvf_gate_sync();
#ifdef __APPLE__
    hvf_pause_start = mach_absolute_time();
#else
    hvf_pause_start = hvf_ns();
#endif
  }
  pthread_mutex_unlock(&hvf_gate_mu);
  hvf_kick_all();
  return (Term)(u32)was;
}

// Hvf.resume() -> U32: lets every vCPU run again.
Term hvf_resume_run(Env e, Term* f, IoWork* w) {
  pthread_mutex_lock(&hvf_gate_mu);
  if (hvf_paused) {
#ifdef __APPLE__
    hvf_pause_total += mach_absolute_time() - hvf_pause_start;
#else
    hvf_pause_total += hvf_ns() - hvf_pause_start;
#endif
  }
  hvf_paused = 0;
  pthread_cond_broadcast(&hvf_gate_cv);
  pthread_mutex_unlock(&hvf_gate_mu);
  return (Term)0;
}

// Hvf.exit_counts() -> List<U32>: for each vCPU that exists, [cpu, n, then
// n pairs of (bucket, count)] for its nonzero hvf_exit_bucket counts (each
// count wraps at 2^32).
Term hvf_exit_counts_run(Env e, Term* f, IoWork* w) {
  static uint32_t ws[HVF_MAX_CPUS * (2 + 2 * 128)];
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&mu);
  u64 n = 0;
  for (uint32_t i = 0; i < HVF_MAX_CPUS; i++) {
    HvfCpu* c = &hvf_cpus[i];
    if (!c->live) {
      continue;
    }
    ws[n++] = i;
    u64 at = n++;
    ws[at] = 0;
    for (uint32_t b = 0; b < 128; b++) {
      uint32_t k = atomic_load_explicit(&c->exits[b], memory_order_relaxed);
      if (k) {
        ws[n++] = b;
        ws[n++] = k;
        ws[at]++;
      }
    }
  }
  Term t = hvf_words(e, ws, n);
  pthread_mutex_unlock(&mu);
  return t;
}

// Hvf.pause_state() -> List<U32>: [paused, vCPUs still inside the guest].
Term hvf_pause_state_run(Env e, Term* f, IoWork* w) {
  pthread_mutex_lock(&hvf_gate_mu);
  uint32_t ws[2] = {(uint32_t)hvf_paused, hvf_running()};
  pthread_mutex_unlock(&hvf_gate_mu);
  if (ws[0] && ws[1]) {
    hvf_kick_all();
  }
  return hvf_words(e, ws, 2);
}

static int hvf_pwrite_all(int fd, const void* p, size_t n, off_t at) {
  const uint8_t* b = p;
  while (n) {
    ssize_t k = pwrite(fd, b, n, at);
    if (k < 0 && errno == EINTR) continue;
    if (k == 0) errno = EIO;
    if (k <= 0) {
      return -1;
    }
    b += k;
    at += k;
    n -= (size_t)k;
  }
  return 0;
}

static int hvf_pread_all(int fd, void* p, size_t n, off_t at) {
  uint8_t* b = p;
  while (n) {
    ssize_t k = pread(fd, b, n, at);
    if (k <= 0) {
      return -1;
    }
    b += k;
    at += k;
    n -= (size_t)k;
  }
  return 0;
}

// Query up to 64 KiB at once, but keep the result for each host page.
// HVF_SAME still maps the base file. HVF_EMPTY is untouched anonymous
// memory (including balloon returns). Reading such a page on macOS
// would allocate it. On a failed probe, inspect the bytes instead.
enum { HVF_SAME, HVF_EMPTY, HVF_DATA };
#ifndef __APPLE__
static int hvf_pagemap = -2;
#endif
static void hvf_ram_chunk(const uint8_t* p, size_t n, size_t pg, uint8_t state[16]) {
  size_t k = (n + pg - 1) / pg; // 4 KiB or larger host pages
  memset(state, HVF_DATA, k);
#ifdef __APPLE__
  char v[16];
  if (mincore((void*)p, n, v) != 0) {
    return;
  }
  for (size_t i = 0; i < k; i++) {
    unsigned char f = (unsigned char)v[i];
    if (!(f & MINCORE_ANONYMOUS)) {
      if (hvf_base_fd >= 0) state[i] = HVF_SAME;
    } else if (f == MINCORE_ANONYMOUS) {
      state[i] = HVF_EMPTY;
    }
  }
#else
  // A page written since mapping the base is anonymous (present
  // without the file bit, or swapped). Fresh RAM reads as shared zeros.
  uint64_t e[16];
  if (hvf_base_fd < 0) {
    return;
  }
  if (hvf_pagemap == -2) {
    hvf_pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  }
  if (hvf_pagemap < 0 || pread(hvf_pagemap, e, k * 8, (off_t)((uintptr_t)p / pg * 8)) != (ssize_t)(k * 8)) {
    return;
  }
  for (size_t i = 0; i < k; i++) {
    int present = (int)(e[i] >> 63 & 1), swapped = (int)(e[i] >> 62 & 1), file = (int)(e[i] >> 61 & 1);
    if (!swapped && (!present || file)) state[i] = HVF_SAME;
  }
#endif
}

static int hvf_punch(int fd, off_t off, off_t len);

// Keep only a run's coordinates. The paused guest's RAM supplies the
// data. A run of discarded pages may have no physical RAM behind it,
// so a failed hole punch must use a separate zero buffer.
typedef struct {
  uint64_t start;
  size_t len;
  int empty;
} HvfRamRun;

static int hvf_ram_flush(int fd, off_t at, HvfRamRun* run) {
  static const uint8_t zero[65536];
  size_t len = run->len;
  if (!len) return 0;
  run->len = 0;
  at += (off_t)run->start;
  if (!run->empty) {
    return hvf_pwrite_all(fd, hvf_ram + run->start, len, at);
  }
  if (hvf_punch(fd, at, (off_t)len) == 0) return 0;
  while (len) {
    size_t n = len < sizeof zero ? len : sizeof zero;
    if (hvf_pwrite_all(fd, zero, n, at) != 0) return -1;
    len -= n;
    at += (off_t)n;
  }
  return 0;
}

// A changed host page can contain both data and 4 KiB zero ranges.
// Merge equal kinds across page and probe boundaries, never over a gap.
static int hvf_ram_queue(int fd, off_t at, HvfRamRun* run, uint64_t pos, size_t len, int discarded, int inc) {
  static const uint8_t zero[4096];
  while (len) {
    size_t n = len < sizeof zero ? len : sizeof zero;
    int empty = discarded || memcmp(hvf_ram + pos, zero, n) == 0;
    if (run->len && (run->empty != empty || run->start + run->len != pos || run->len >= 1048576)) {
      if (hvf_ram_flush(fd, at, run) != 0) return -1;
    }
    // A fresh file already reads as zero. A clone or an in-place
    // hibernation update must explicitly replace the previous contents.
    if (!empty || inc) {
      if (!run->len) {
        run->start = pos;
        run->empty = empty;
      }
      run->len += n;
    }
    pos += n;
    len -= n;
  }
  return 0;
}

static int hvf_put_ram(int fd, off_t at) {
  int inc = hvf_commit_cloned && hvf_base_fd >= 0 && (uint64_t)at == hvf_base_off;
  if (!inc && hvf_commit_cloned && ftruncate(fd, at) != 0) {
    return -1;
  }
  size_t pg = (size_t)getpagesize();
  if (pg < 4096) {
    errno = EINVAL;
    return -1;
  }
  HvfRamRun run = {0};
  for (uint64_t o = 0; o < hvf_ram_size; o += 65536) {
    size_t n = hvf_ram_size - o < 65536 ? (size_t)(hvf_ram_size - o) : 65536;
    uint8_t state[16];
    hvf_ram_chunk(hvf_ram + o, n, pg, state);
    for (size_t i = 0; i < n; i += pg) {
      uint8_t kind = state[i / pg];
      if (inc && kind == HVF_SAME) continue;
      size_t k = n - i < pg ? n - i : pg;
      if (hvf_ram_queue(fd, at, &run, o + i, k, kind == HVF_EMPTY, inc) != 0) return -1;
    }
  }
  if (hvf_ram_flush(fd, at, &run) != 0) return -1;
  return ftruncate(fd, at + (off_t)hvf_ram_size);
}

// What a snapshot being written holds between Hvf.snap_save and
// Hvf.snap_commit: the machine words and the GIC state (each vCPU keeps its
// own registers in c->saved).
static struct {
  uint32_t* words;
  u64       nwords;
  uint8_t*  gic;
  size_t    ngic;
} hvf_snapw;

static void hvf_snapw_free(void) {
  free(hvf_snapw.words);
  free(hvf_snapw.gic);
  memset(&hvf_snapw, 0, sizeof hvf_snapw);
}

static uint32_t hvf_snap_ncpus(void) {
  uint32_t ncpus = 0;
  for (int i = 0; i < HVF_MAX_CPUS; i++) {
    if (hvf_cpus[i].created) {
      ncpus = (uint32_t)i + 1;
    }
  }
  return ncpus;
}

// Hvf.snap_save(words) -> List<U32>: takes the machine words, has every
// created vCPU save its registers on its own thread, and saves the GIC, for
// Hvf.snap_commit. Answers the sizes src/vmm/snapfile.bend lays the file
// out from: [version, RAM base, RAM size, argv length, word count, GIC
// length (each hi, lo), vCPUs, then each vCPU's blob length (hi, lo)].
Term hvf_snap_save_run(Env e, Term* f, IoWork* w) {
  hvf_snapw_free();
  hvf_snapw.words = hvf_u32s(e, f[0], &hvf_snapw.nwords);
  int live = 0;
  pthread_mutex_lock(&hvf_gate_mu);
  hvf_gate_sync();
  hvf_save_gen++;
  for (int i = 0; i < HVF_MAX_CPUS; i++) {
    live += hvf_cpus[i].live && hvf_cpus[i].created;
  }
  hvf_saving = live;
  pthread_cond_broadcast(&hvf_gate_cv);
  pthread_mutex_unlock(&hvf_gate_mu);
  for (int i = 0; i < HVF_MAX_CPUS; i++) {
    if (hvf_cpus[i].live) {
      pthread_mutex_lock(&hvf_cpus[i].mu);
      hvf_cpus[i].save_pending = 1;
      pthread_cond_signal(&hvf_cpus[i].cv);
      pthread_mutex_unlock(&hvf_cpus[i].mu);
    }
  }
  pthread_mutex_lock(&hvf_gate_mu);
  while (hvf_saving > 0) {
    pthread_cond_wait(&hvf_gate_cv, &hvf_gate_mu);
  }
  pthread_mutex_unlock(&hvf_gate_mu);
  vmb_gic_save(&hvf_snapw.gic, &hvf_snapw.ngic);
  uint32_t ncpus = hvf_snap_ncpus();
  uint32_t ws[12 + 2 * HVF_MAX_CPUS];
  uint64_t v[5] = {hvf_ram_base, hvf_ram_size, hvf_arglen, hvf_snapw.nwords, hvf_snapw.ngic};
  ws[0]         = HVF_HYPERVISOR;
  for (int i = 0; i < 5; i++) {
    ws[1 + 2 * i] = (uint32_t)(v[i] >> 32);
    ws[2 + 2 * i] = (uint32_t)v[i];
  }
  ws[11] = ncpus;
  for (uint32_t i = 0; i < ncpus; i++) {
    uint64_t sz       = hvf_cpus[i].created ? hvf_cpus[i].nsaved : 0;
    ws[12 + 2 * i]    = (uint32_t)(sz >> 32);
    ws[12 + 2 * i + 1] = (uint32_t)sz;
  }
  return hvf_words(e, ws, 12 + 2 * ncpus);
}

// Hvf.snap_drop() -> U32: frees what Hvf.snap_save held, unwritten.
Term hvf_snap_drop_run(Env e, Term* f, IoWork* w) {
  hvf_snapw_free();
  return (Term)0;
}

// Carries out one piece of a plan (Snapf.piece.wire) at p[*i]; 0, or -1.
static int hvf_snap_piece(int fd, const uint32_t* p, u64 n, u64* i) {
  if (*i + 3 > n) {
    return -1;
  }
  uint32_t kind = p[*i];
  off_t    at   = (off_t)(((uint64_t)p[*i + 1] << 32) | p[*i + 2]);
  *i += 3;
  switch (kind) {
    case 0: {
      if (*i + 1 > n || *i + 1 + p[*i] > n) {
        return -1;
      }
      uint32_t cnt = p[(*i)++];
      uint8_t* b   = io_mem(malloc(cnt ? cnt : 1));
      for (uint32_t k = 0; k < cnt; k++) {
        b[k] = (uint8_t)p[*i + k];
      }
      *i += cnt;
      int r = hvf_pwrite_all(fd, b, cnt, at);
      free(b);
      return r;
    }
    case 1:
      return hvf_pwrite_all(fd, hvf_snapw.words, hvf_snapw.nwords * 4, at);
    case 2:
      return hvf_pwrite_all(fd, hvf_snapw.gic, hvf_snapw.ngic, at);
    case 3: {
      if (*i + 1 > n || p[*i] >= HVF_MAX_CPUS) {
        return -1;
      }
      HvfCpu* c = &hvf_cpus[p[(*i)++]];
      return c->created ? hvf_pwrite_all(fd, c->saved, c->nsaved, at) : 0;
    }
    case 4:
      return hvf_put_ram(fd, at);
    case 5:
      return hvf_pwrite_all(fd, hvf_argbuf, hvf_arglen, at);
  }
  return -1;
}

// Hvf.snap_commit(path, plan) -> U32: writes what Hvf.snap_save held
// where the plan (src/vmm/snapfile.bend) puts each part, into a new file at
// path (Bend's temporary name, Snapf.tmp; Hvf.rename then puts it in
// place), then frees it. A failed write removes the file. 0, or an errno.
Term hvf_snap_commit_run(Env e, Term* f, IoWork* w) {
  u64       n;
  char*     path = io_cstr(e, f[0], &n);
  u64       np;
  uint32_t* plan = hvf_u32s(e, f[1], &np);
  int       err  = 0;
  // the guest's whole RAM: the file's mode is the plan's first word
  // (Files.private: this user alone), and it is never written through a
  // symlink planted at the path
  // RAM that maps a base snapshot: the new file starts as the base's clone
  // (copy-on-write where the file system can), so hvf_put_ram writes only
  // what changed
  int fd            = -1;
  hvf_commit_cloned = 0;
#ifdef __APPLE__
  if (np && hvf_base_fd >= 0 && fclonefileat(hvf_base_fd, AT_FDCWD, path, 0) == 0) {
    fd = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0 && fchmod(fd, (mode_t)plan[0]) == 0) {
      hvf_commit_cloned = 1;
    } else {
      if (fd >= 0) {
        close(fd);
      }
      unlink(path);
      fd = -1;
    }
  }
#endif
  if (fd < 0 && np) {
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, (mode_t)plan[0]);
  }
#ifndef __APPLE__
  if (fd >= 0 && hvf_base_fd >= 0 && ioctl(fd, FICLONE, hvf_base_fd) == 0) {
    hvf_commit_cloned = 1;
  }
#endif
  if (fd < 0) {
    err = np ? errno : EINVAL;
  } else {
    errno = 0;
    for (u64 i = 1; !err && i < np;) {
      if (hvf_snap_piece(fd, plan, np, &i) != 0) {
        err = errno ? errno : EIO;
      }
    }
    if (fsync(fd) != 0 && !err) {
      err = errno;
    }
    close(fd);
    if (err) {
      unlink(path);
    }
  }
  free(path);
  free(plan);
  hvf_snapw_free();
  return (Term)(u32)err;
}

// Hvf.rename(from, to) -> U32: 0, or an errno. A rename replaces a symlink
// at to rather than following it, and a file mapped (a restored snapshot's
// RAM) keeps its old contents.
Term hvf_rename_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* from = io_cstr(e, f[0], &n);
  char* to   = io_cstr(e, f[1], &n);
  int   err  = rename(from, to) == 0 ? 0 : errno;
  free(from);
  free(to);
  return (Term)(u32)err;
}

// The snapshot being read for a restore (-1: none). It becomes hvf_snap.fd,
// which RAM maps from, only once Hvf.snap_load has read every part.
static int hvf_snap_rfd = -1;

// Hvf.snap_open(path) -> List<U32>: opens a snapshot for a restore;
// Hvf.snap_peek and Hvf.snap_load read it where src/vmm/snapfile.bend says.
// [0, this host's snapshot version, the file's size (hi, lo)], or [errno]
// (EBUSY once a snapshot is restored).
Term hvf_snap_open_run(Env e, Term* f, IoWork* w) {
  u64         n;
  char*       path = io_cstr(e, f[0], &n);
  int         fd   = hvf_snap.active ? -1 : open(path, O_RDONLY | O_CLOEXEC);
  struct stat st;
  free(path);
  if (fd < 0 || fstat(fd, &st) != 0) {
    uint32_t err = hvf_snap.active ? EBUSY : (uint32_t)errno;
    if (fd >= 0) {
      close(fd);
    }
    return hvf_words(e, &err, 1);
  }
  if (hvf_snap_rfd >= 0) {
    close(hvf_snap_rfd);
  }
  hvf_snap_rfd   = fd;
  uint64_t sz    = (uint64_t)st.st_size;
  uint32_t ws[4] = {0, HVF_HYPERVISOR, (uint32_t)(sz >> 32), (uint32_t)sz};
  return hvf_words(e, ws, 4);
}

// Hvf.snap_peek(off_hi, off_lo, len) -> List<U32>: up to len (at most 64)
// bytes of the open snapshot at the offset; short at its end ([] when none
// is open).
Term hvf_snap_peek_run(Env e, Term* f, IoWork* w) {
  uint8_t  b[64];
  uint32_t len = (u32)f[2] < sizeof b ? (u32)f[2] : (uint32_t)sizeof b;
  uint64_t off = hvf_u64(f[0], f[1]);
  ssize_t  k   = hvf_snap_rfd >= 0 && off <= HVF_SNAP_MAX_OFF ? pread(hvf_snap_rfd, b, len, (off_t)off) : -1;
  return io_list(e, (const char*)b, k > 0 ? (u64)k : 0);
}

// A part the load reads: (offset, length) from ws at *i, into a new buffer
// (with room for one more byte); 0, or -1. Bend's layout already bounds
// every part (src/vmm/snapfile.bend); the host refuses a length past the
// largest part (2^28 bytes of machine words) or an offset that could wrap
// anyway, so its memory safety does not rest on that alone.
static int hvf_snap_part(const uint32_t* ws, u64 n, u64* i, uint8_t** out, uint64_t* len) {
  *out = NULL;
  if (*i + 4 > n) {
    return -1;
  }
  uint64_t off = ((uint64_t)ws[*i] << 32) | ws[*i + 1];
  *len         = ((uint64_t)ws[*i + 2] << 32) | ws[*i + 3];
  *i += 4;
  if (*len > HVF_SNAP_MAX_PART || off > HVF_SNAP_MAX_OFF) {
    return -1;
  }
  *out = malloc(*len + 1);
  return *out && hvf_pread_all(hvf_snap_rfd, *out, *len, (off_t)off) == 0 ? 0 : -1;
}

// Hvf.snap_load(layout) -> U32: reads argv, the machine words, the GIC
// state and the vCPU blobs where the layout (Snapf.load.wire) puts them;
// RAM maps later, by Hvf.init. 0, or an errno; nothing of a failed load is
// kept.
Term hvf_snap_load_run(Env e, Term* f, IoWork* w) {
  u64         n;
  uint32_t*   ws = hvf_u32s(e, f[0], &n);
  u64         i  = 6;
  uint8_t *   args = NULL, *words = NULL, *gic = NULL;
  uint8_t*    cpu[HVF_MAX_CPUS] = {0};
  size_t      ncpu[HVF_MAX_CPUS] = {0};
  uint64_t    nargs = 0, nw = 0, ngic = 0, ram_size = 0, ram_off = 0;
  uint32_t    ncpus = 0;
  struct stat st;
  int         bad = hvf_snap_rfd < 0 || hvf_snap.active || n < 19 || hvf_snap_part(ws, n, &i, &args, &nargs)
    || hvf_snap_part(ws, n, &i, &words, &nw) || hvf_snap_part(ws, n, &i, &gic, &ngic);
  if (!bad) {
    ram_size = ((uint64_t)ws[2] << 32) | ws[3];
    ram_off  = ((uint64_t)ws[4] << 32) | ws[5];
    ncpus    = ws[i++];
    // RAM maps from the file at ram_off: page-aligned, and all of it there
    // (a short file would fault the VMM on the first touch past its end)
    bad = ncpus > HVF_MAX_CPUS || i + 4 * (u64)ncpus != n || nw % 4 != 0 || ram_size == 0
      || ram_size > HVF_SNAP_MAX_OFF || ram_off > HVF_SNAP_MAX_OFF || ram_off % 16384 != 0
      || fstat(hvf_snap_rfd, &st) != 0 || (uint64_t)st.st_size < ram_off + ram_size;
  }
  for (uint32_t c = 0; !bad && c < ncpus; c++) {
    uint64_t len = 0;
    bad          = hvf_snap_part(ws, n, &i, &cpu[c], &len);
    ncpu[c]      = (size_t)len;
    if (!bad && len == 0) {
      free(cpu[c]);
      cpu[c] = NULL;
    }
  }
  if (bad) {
    free(ws);
    free(args);
    free(words);
    free(gic);
    for (uint32_t c = 0; c < HVF_MAX_CPUS; c++) {
      free(cpu[c]);
    }
    return (Term)(u32)EINVAL;
  }
  hvf_snap.ram_base = ((uint64_t)ws[0] << 32) | ws[1];
  hvf_snap.ram_size = ram_size;
  hvf_snap.ram_off  = ram_off;
  free(ws);
  args[nargs]       = 0;
  hvf_snap.args     = (char*)args;
  hvf_snap.nargs    = nargs;
  hvf_snap.words    = (uint32_t*)words;
  hvf_snap.nwords   = nw / 4;
  hvf_snap.gic      = gic;
  hvf_snap.ngic     = (size_t)ngic;
  hvf_snap.ncpus    = ncpus;
  memcpy(hvf_snap.cpu, cpu, sizeof cpu);
  memcpy(hvf_snap.ncpu, ncpu, sizeof ncpu);
  hvf_snap.fd     = hvf_snap_rfd;
  hvf_snap_rfd    = -1;
  hvf_snap.active = 1;
#ifdef __APPLE__
  hvf_restore_now = mach_absolute_time();
#endif
  return (Term)0;
}

// Hvf.snap_info() -> List<U32>: [ncpus, RAM MiB, then 1 per vCPU whose
// registers Hvf.snap_load read, 0 otherwise].
Term hvf_snap_info_run(Env e, Term* f, IoWork* w) {
  uint32_t ws[2 + HVF_MAX_CPUS] = {hvf_snap.ncpus, (uint32_t)(hvf_snap.ram_size >> 20)};
  for (uint32_t i = 0; i < hvf_snap.ncpus; i++) {
    ws[2 + i] = hvf_snap.cpu[i] != NULL;
  }
  return hvf_words(e, ws, 2 + hvf_snap.ncpus);
}

// Hvf.snap_args() -> List<String>: the argv the snapshotted VMM ran with.
Term hvf_snap_args_run(Env e, Term* f, IoWork* w) {
  Term   xs = term_pak(CID(Nil), 0);
  size_t starts[4096], k = 0;
  for (size_t i = 0; i < hvf_snap.nargs && k < 4096; i += strnlen(hvf_snap.args + i, hvf_snap.nargs - i) + 1) {
    starts[k++] = i;
  }
  while (k > 0) {
    k--;
    const char* a = hvf_snap.args + starts[k];
    xs = io_node(e, CID(Con), io_str(e, a, strlen(a)), xs);
  }
  return xs;
}

// Hvf.snap_machine() -> List<U32>: the encoded machine (src/vmm/snapshot.bend).
Term hvf_snap_machine_run(Env e, Term* f, IoWork* w) {
  return hvf_words(e, hvf_snap.words, hvf_snap.nwords);
}

// Hvf.snap_gic() -> U32: restores the GIC state, once every vCPU exists.
Term hvf_snap_gic_run(Env e, Term* f, IoWork* w) {
  if (!hvf_snap.ngic) {
    return (Term)0;
  }
  return (Term)(vmb_gic_restore(hvf_snap.gic, hvf_snap.ngic) == 0 ? 0 : HVF_ERR);
}

// Paths the VMM makes things at (src/vmm/hostfiles.bend decides from
// these facts)
// =====================================================================
#include <sys/un.h>

// Removes path only when it is a socket (lstat: never through a symlink).
static int hvf_unlink_sock(const char* path) {
  struct stat st;
  if (lstat(path, &st) != 0) {
    return errno;
  }
  if (!S_ISSOCK(st.st_mode)) {
    return ENOTSOCK;
  }
  return unlink(path) != 0 ? errno : 0;
}

// Hvf.sock_facts(path) -> List<U32>: [what path holds (lstat: 0 nothing,
// 1 a socket, 2 anything else), 1 when a process answers on it (a stream
// connect is accepted, or the socket is a datagram one: EPROTOTYPE)].
Term hvf_sock_facts_run(Env e, Term* f, IoWork* w) {
  u64         n;
  char*       path = io_cstr(e, f[0], &n);
  struct stat st;
  uint32_t    ws[2] = {0, 0};
  if (lstat(path, &st) == 0) {
    ws[0] = S_ISSOCK(st.st_mode) ? 1 : 2;
  }
  struct sockaddr_un a = {0};
  a.sun_family         = AF_UNIX;
  if (ws[0] == 1 && n < sizeof a.sun_path) {
    memcpy(a.sun_path, path, n + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
      ws[1] = connect(fd, (struct sockaddr*)&a, sizeof a) == 0 || errno == EPROTOTYPE;
      close(fd);
    }
  }
  free(path);
  return hvf_words(e, ws, 2);
}

// Hvf.sock_remove(path) -> U32: removes a socket Bend found dead
// (Files.listen); never anything but a socket. 0, or an errno.
Term hvf_sock_remove_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  int   err  = hvf_unlink_sock(path);
  free(path);
  return (Term)(u32)err;
}

// Hvf.mkdir(path, mode) -> U32: 0, or an errno (EEXIST when it is there).
Term hvf_mkdir_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  int   err  = mkdir(path, (mode_t)(u32)f[1]) != 0 ? errno : 0;
  free(path);
  return (Term)(u32)err;
}

// Hvf.dir_facts(path) -> List<U32>: [what path is (lstat: 0 nothing, 1 a
// directory, 2 anything else), 1 when it is this user's, its permission
// bits]; Files.dir_trusted decides.
Term hvf_dir_facts_run(Env e, Term* f, IoWork* w) {
  u64         n;
  char*       path = io_cstr(e, f[0], &n);
  struct stat st;
  uint32_t    ws[3] = {0, 0, 0};
  if (lstat(path, &st) == 0) {
    ws[0] = S_ISDIR(st.st_mode) ? 1 : 2;
    ws[1] = st.st_uid == getuid();
    ws[2] = (uint32_t)(st.st_mode & 07777);
  }
  free(path);
  return hvf_words(e, ws, 3);
}

// Hvf.path_facts(path) -> List<U32>: what path is, not through a symlink
// (lstat): [1 when it is there, its mode bits (st_mode: Files.kind reads
// the type), size (hi, lo), mtime in seconds since 1970 (hi, lo)].
Term hvf_path_facts_run(Env e, Term* f, IoWork* w) {
  u64         n;
  char*       path = io_cstr(e, f[0], &n);
  struct stat st;
  uint32_t    ws[6] = {0, 0, 0, 0, 0, 0};
  if (lstat(path, &st) == 0) {
    uint64_t sz = (uint64_t)st.st_size, mt = (uint64_t)HVF_MTIME(st);
    ws[0] = 1;
    ws[1] = (uint32_t)st.st_mode;
    ws[2] = (uint32_t)(sz >> 32);
    ws[3] = (uint32_t)sz;
    ws[4] = (uint32_t)(mt >> 32);
    ws[5] = (uint32_t)mt;
  }
  free(path);
  return hvf_words(e, ws, 6);
}

// Hvf.set_mtime(path, hi, lo) -> U32: sets path's modification time to
// (hi, lo) seconds since 1970, not through a symlink; its access time
// stays. 0, or an errno.
Term hvf_set_mtime_run(Env e, Term* f, IoWork* w) {
  u64             n;
  char*           path  = io_cstr(e, f[0], &n);
  struct timespec ts[2] = {{0, UTIME_OMIT}, {(time_t)hvf_u64(f[1], f[2]), 0}};
  int             err   = utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) != 0 ? errno : 0;
  free(path);
  return (Term)(u32)err;
}

// Hvf.fsync(path, dir) -> U32: writes path's data and metadata to the disk
// (macOS: F_FULLFSYNC, past the drive's cache), a directory when dir is 1
// (its entries: a rename into it). Never through a symlink. 0, or an errno.
Term hvf_fsync_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  int   fd   = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | ((u32)f[1] ? O_DIRECTORY : 0));
  int   err  = fd < 0 ? errno : 0;
  if (fd >= 0) {
#ifdef __APPLE__
    if (fcntl(fd, F_FULLFSYNC) != 0 && fsync(fd) != 0) {
      err = errno;
    }
#else
    if (fsync(fd) != 0) {
      err = errno;
    }
#endif
    close(fd);
  }
  free(path);
  return (Term)(u32)err;
}

// Hvf.chmod(path, mode) -> U32: sets path's permission bits (mode & 07777),
// never through a symlink (the file is opened O_NOFOLLOW, then fchmod).
// 0, or an errno.
Term hvf_chmod_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  int   fd   = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  int   err  = fd < 0 ? errno : fchmod(fd, (mode_t)((u32)f[1] & 07777)) != 0 ? errno : 0;
  if (fd >= 0) {
    close(fd);
  }
  free(path);
  return (Term)(u32)err;
}

// The LAN NIC (--lan DIR; src/virtio/lan.bend decides where each frame
// goes)
// =====================================================================
//
// Every VM on a LAN binds a Unix datagram socket DIR/<mac>.sock, one
// Ethernet frame per datagram. A frame for one MAC is sent to that socket; a
// frame for every VM to each socket in DIR but this VM's own. The host holds
// at most one received frame for the guest until Bend releases it
// (Hvf.lan_release). DIR is this user's alone (mode 0700): only this user's
// VMs reach each other. No root, no entitlement.
#include <dirent.h>
#include <sys/un.h>

// A LAN packet: the 12-byte virtio_net_hdr and an Ethernet frame without
// FCS, up to 64 KiB with TSO (src/virtio/lan.bend). One Unix datagram
// carries at most HVF_LAN_DGRAM bytes (macOS's default
// net.local.dgram.maxdgram); a packet past that goes in pieces, each a
// 12-byte piece header (0xFF, 0, 0, 0, the packet's length, the piece's
// offset; a virtio_net_hdr never starts with 0xFF) and up to
// HVF_LAN_DGRAM - 12 bytes, in order, which the receiver joins again.
#define HVF_LAN_FRAME 65600
#define HVF_LAN_DGRAM 2048
#define HVF_LAN_PIECE (HVF_LAN_DGRAM - 12)
#define HVF_LAN_PARTS 8 // senders whose packets are being joined at once

// Keep the invalid descriptors separate so the frame buffers live in
// zero-fill storage instead of adding nearly 580 KiB to every binary.
static struct {
  int fd;
  int wake[2];
} hvf_lan_io = {.fd = -1, .wake = {-1, -1}};

static struct {
  char     dir[104];
  char     self[32];
  uint8_t  held[HVF_LAN_FRAME];
  uint32_t held_len;
  // packets arriving in pieces, by sender (its socket's name)
  struct {
    char     from[108];
    uint32_t total, got;
    uint8_t  buf[HVF_LAN_FRAME];
  } part[HVF_LAN_PARTS];
  uint32_t part_next;
  uint8_t  dgram[HVF_LAN_DGRAM];
} hvf_lan;

static int hvf_lan_addr(struct sockaddr_un* a, const char* name);

#if defined(__APPLE__) || defined(HVF_TEST_CONNECTED_LAN)
// A named Unix datagram send temporarily connects and disconnects in XNU.
// Keep the receiver unconnected. Each outgoing peer gets its own socket,
// used only by the LAN send effect. Serialize complete frames with cleanup.
#define HVF_LAN_CONNECTED 1
#define HVF_LAN_PEERS 256
typedef struct {
  int   fd;
  dev_t dev;
  ino_t ino;
  char  name[32];
} HvfLanTx;

static struct {
  HvfLanTx peer[HVF_LAN_PEERS];
  int      count;
  int      stopped;
  int      warned;
} hvf_tx;
static pthread_mutex_t hvf_tx_lock = PTHREAD_MUTEX_INITIALIZER;

static void hvf_tx_drop(int i) {
  close(hvf_tx.peer[i].fd);
  hvf_tx.peer[i] = hvf_tx.peer[--hvf_tx.count];
}

static void hvf_tx_stop(void) {
  pthread_mutex_lock(&hvf_tx_lock);
  hvf_tx.stopped = 1;
  while (hvf_tx.count) {
    hvf_tx_drop(hvf_tx.count - 1);
  }
  pthread_mutex_unlock(&hvf_tx_lock);
}

// Bind before connecting so recvfrom can distinguish concurrent fragment
// streams. XNU keeps the bound address in unp_addr after unlink. A fresh
// name also prevents a reconnect from completing an old partial frame.
static int hvf_tx_open(struct sockaddr_un* dest) {
  struct sockaddr_un src;
  char               tmp[20];
  unsigned long long id;
  arc4random_buf(&id, sizeof id);
  snprintf(tmp, sizeof tmp, ".t%016llx", id);
  if (hvf_lan_addr(&src, tmp) != 0) {
    return -1;
  }
  int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (fd < 0) {
    if (!hvf_tx.warned && (errno == EMFILE || errno == ENFILE)) {
      hvf_tx.warned = 1;
      perror("bend-vmm: LAN sender descriptor limit");
    }
    return -1;
  }
  if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
      bind(fd, (struct sockaddr*)&src, sizeof src) < 0) {
    close(fd);
    return -1;
  }
  int mode = chmod(src.sun_path, 0600);
  if (unlink(src.sun_path) < 0 || mode < 0 || connect(fd, (struct sockaddr*)dest, sizeof *dest) < 0) {
    close(fd);
    return -1;
  }
  int sz = 1 << 20;
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
  return fd;
}

static int hvf_tx_same(HvfLanTx* p, const struct stat* st) {
  return S_ISSOCK(st->st_mode) && p->dev == st->st_dev && p->ino == st->st_ino;
}

static int hvf_tx_peer(const char* name, struct sockaddr_un* dest) {
  struct stat st;
  if (hvf_tx.stopped || strlen(name) >= sizeof hvf_tx.peer[0].name || strchr(name, '/')) {
    return -1;
  }
  int live = lstat(dest->sun_path, &st) == 0 && S_ISSOCK(st.st_mode);
  for (int i = 0; i < hvf_tx.count; i++) {
    HvfLanTx* p = &hvf_tx.peer[i];
    if (!strcmp(p->name, name)) {
      if (live && hvf_tx_same(p, &st)) {
        return i;
      }
      hvf_tx_drop(i);
      break;
    }
  }
  if (!live) {
    return -1;
  }
  // Prune on discovery, before opening another descriptor. The process
  // limit can be lower than the table limit. Never evict a live peer.
  for (int i = hvf_tx.count - 1; i >= 0; i--) {
    struct sockaddr_un a;
    struct stat        old;
    HvfLanTx*          p = &hvf_tx.peer[i];
    if (hvf_lan_addr(&a, p->name) != 0 || lstat(a.sun_path, &old) < 0 || !hvf_tx_same(p, &old)) {
      hvf_tx_drop(i);
    }
  }
  if (hvf_tx.count == HVF_LAN_PEERS) {
    if (!hvf_tx.warned) {
      hvf_tx.warned = 1;
      fprintf(stderr, "bend-vmm: LAN sender limit (%d peers) reached\n", HVF_LAN_PEERS);
    }
    return -1;
  }
  int fd = hvf_tx_open(dest);
  if (fd < 0) {
    return -1;
  }
  HvfLanTx* p = &hvf_tx.peer[hvf_tx.count];
  p->fd = fd;
  p->dev = st.st_dev;
  p->ino = st.st_ino;
  strcpy(p->name, name);
  return hvf_tx.count++;
}
#endif

// This VM's socket leaves the LAN when the VMM exits.
static void hvf_lan_leave(void) {
#ifdef HVF_LAN_CONNECTED
  hvf_tx_stop();
#endif
  struct sockaddr_un a;
  if (hvf_lan_io.fd >= 0 && hvf_lan_addr(&a, hvf_lan.self) == 0) {
    unlink(a.sun_path);
  }
}

static int hvf_lan_addr(struct sockaddr_un* a, const char* name) {
  memset(a, 0, sizeof *a);
  a->sun_family = AF_UNIX;
  int k         = snprintf(a->sun_path, sizeof a->sun_path, "%s/%s", hvf_lan.dir, name);
  return k > 0 && k < (int)sizeof a->sun_path ? 0 : -1;
}

// Hvf.lan_open(dir, name, mode, replace) -> U32: binds this VM's socket,
// name (Bend's: Files.lan_sock), on the LAN in dir, which Bend trusts
// (src/vmm/hostfiles.bend, Files.dir_trusted), with mode; replace
// (Files.listen) removes a dead socket of that name first. 0, or an errno.
Term hvf_lan_open_run(Env e, Term* f, IoWork* w) {
  u64      n;
  char*    dir = io_cstr(e, f[0], &n);
  u64      nm;
  char*    name = io_cstr(e, f[1], &nm);
  int      err = 0;
  if (nm == 0 || nm >= sizeof hvf_lan.self || n == 0 || n >= sizeof hvf_lan.dir) {
    err = EINVAL;
  }
  struct sockaddr_un a;
  if (!err) {
    memcpy(hvf_lan.dir, dir, n + 1);
    memcpy(hvf_lan.self, name, nm + 1);
    if (hvf_lan_addr(&a, hvf_lan.self) != 0) {
      err = ENAMETOOLONG;
    }
  }
  if (!err) {
    if ((u32)f[3] != 0) {
      hvf_unlink_sock(a.sun_path); // a VM that ended without removing it
    }
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    int sz = 1 << 20;
    if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof a) != 0 || pipe(hvf_lan_io.wake) != 0) {
      err = errno;
      if (fd >= 0) {
        close(fd);
      }
    } else {
      chmod(a.sun_path, (mode_t)(u32)f[2]);
      setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
      setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
      fcntl(fd, F_SETFL, O_NONBLOCK);
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      fcntl(hvf_lan_io.wake[0], F_SETFL, O_NONBLOCK);
      fcntl(hvf_lan_io.wake[0], F_SETFD, FD_CLOEXEC);
      fcntl(hvf_lan_io.wake[1], F_SETFD, FD_CLOEXEC);
      hvf_lan_io.fd = fd;
      atexit(hvf_lan_leave);
    }
  }
  free(dir);
  free(name);
  return (Term)(u32)err;
}

// A packet to one peer. A missing piece loses the entire frame.
static int hvf_lan_frame(int fd, struct sockaddr_un* dest, struct iovec* iov, int niov, u64 total) {
  struct msghdr m = {.msg_name = dest, .msg_namelen = dest ? sizeof *dest : 0};
  if (total <= HVF_LAN_DGRAM) {
    m.msg_iov = iov;
    m.msg_iovlen = niov;
    return sendmsg(fd, &m, MSG_DONTWAIT) < 0 ? errno : 0;
  }
  static uint8_t pk[HVF_LAN_FRAME];
  u64            at = 0;
  for (int i = 0; i < niov; i++) {
    memcpy(pk + at, iov[i].iov_base, iov[i].iov_len);
    at += iov[i].iov_len;
  }
  for (u64 off = 0; off < total; off += HVF_LAN_PIECE) {
    uint8_t      h[12] = {0xFF, 0, 0, 0};
    uint32_t     t = (uint32_t)total, o = (uint32_t)off;
    u64          n = total - off < HVF_LAN_PIECE ? total - off : HVF_LAN_PIECE;
    memcpy(h + 4, &t, 4);
    memcpy(h + 8, &o, 4);
    struct iovec  v[2] = {{h, 12}, {pk + off, n}};
    m.msg_iov = v;
    m.msg_iovlen = 2;
    if (sendmsg(fd, &m, MSG_DONTWAIT) < 0) {
      return errno;
    }
  }
  return 0;
}

static void hvf_lan_sendto(const char* name, struct iovec* iov, int niov, u64 total) {
  struct sockaddr_un a;
  if (hvf_lan_addr(&a, name) != 0) {
    return;
  }
#ifdef HVF_LAN_CONNECTED
  pthread_mutex_lock(&hvf_tx_lock);
  int i = hvf_tx_peer(name, &a);
  if (i >= 0) {
    int err = hvf_lan_frame(hvf_tx.peer[i].fd, NULL, iov, niov, total);
    // Keep the connection under queue pressure. Never retry part of a
    // frame on a replacement peer or fall back to a named send.
    if (err == ECONNRESET || err == ECONNREFUSED || err == ENOTCONN || err == EPIPE || err == EBADF) {
      hvf_tx_drop(i);
    }
  }
  pthread_mutex_unlock(&hvf_tx_lock);
#else
  (void)hvf_lan_frame(hvf_lan_io.fd, &a, iov, niov, total);
#endif
}

// Hvf.lan_send(name, iovs) -> U32: sends the frame in guest RAM at iovs to
// the socket name in the LAN directory (Bend names it: Files.lan_sock, or
// each of Files.lan_peers for a broadcast); a VM gone or full drops it, as
// does a frame past HVF_LAN_FRAME bytes or a piece outside RAM. 0.
Term hvf_lan_send_run(Env e, Term* f, IoWork* w) {
  u64      nn, nb;
  char*    name = io_cstr(e, f[0], &nn);
  char*    b    = io_cbuf(e, f[1], &nb, CID(Con));
  uint8_t* hva[HVF_MAX_IOVS];
  u64      len[HVF_MAX_IOVS];
  int      k = hvf_lan_io.fd >= 0 ? hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS) : -1;
  struct iovec iov[HVF_MAX_IOVS];
  u64          total = 0;
  for (int i = 0; i < k; i++) {
    iov[i].iov_base = hva[i];
    iov[i].iov_len  = len[i];
    total += len[i];
  }
  if (k > 0 && total <= HVF_LAN_FRAME && nn > 0) {
    hvf_lan_sendto(name, iov, k, total);
  }
  free(name);
  free(b);
  return (Term)0;
}

// Hvf.lan_names() -> List<String>: this VM's socket name, then the names
// in the LAN directory (Files.lan_peers picks a broadcast's).
Term hvf_lan_names_run(Env e, Term* f, IoWork* w) {
  Term  xs = term_pak(CID(Nil), 0);
  DIR*  d  = hvf_lan_io.fd >= 0 ? opendir(hvf_lan.dir) : NULL;
  for (struct dirent* de; d && (de = readdir(d)) != NULL;) {
    xs = io_node(e, CID(Con), io_str(e, de->d_name, strlen(de->d_name)), xs);
  }
  if (d) {
    closedir(d);
  }
  return io_node(e, CID(Con), io_str(e, hvf_lan.self, strlen(hvf_lan.self)), xs);
}

// A piece from a sender: joined to its packet; the packet's length once it
// is whole (then held), else 0. A piece out of order drops what was joined.
static uint32_t hvf_lan_piece(const char* from, const uint8_t* d, size_t n) {
  uint32_t total, off;
  memcpy(&total, d + 4, 4);
  memcpy(&off, d + 8, 4);
  n -= 12;
  int k = -1;
  for (int i = 0; i < HVF_LAN_PARTS; i++) {
    if (hvf_lan.part[i].total && !strcmp(hvf_lan.part[i].from, from)) {
      k = i;
    }
  }
  if (off == 0) {
    if (k < 0) {
      k                 = (int)(hvf_lan.part_next++ % HVF_LAN_PARTS);
    }
    snprintf(hvf_lan.part[k].from, sizeof hvf_lan.part[k].from, "%s", from);
    hvf_lan.part[k].total = total;
    hvf_lan.part[k].got   = 0;
  }
  if (k < 0 || total != hvf_lan.part[k].total || off != hvf_lan.part[k].got || total > HVF_LAN_FRAME || off + n > total) {
    if (k >= 0) {
      hvf_lan.part[k].total = 0;
    }
    return 0;
  }
  memcpy(hvf_lan.part[k].buf + off, d + 12, n);
  hvf_lan.part[k].got += (uint32_t)n;
  if (hvf_lan.part[k].got < total) {
    return 0;
  }
  memcpy(hvf_lan.held, hvf_lan.part[k].buf, total);
  hvf_lan.part[k].total = 0;
  return total;
}

static Term hvf_lan_read(Env e, IoWork* w) {
  for (;;) {
    struct sockaddr_un from = {0};
    socklen_t          fl   = sizeof from;
    ssize_t            n    = recvfrom(hvf_lan_io.fd, hvf_lan.dgram, sizeof hvf_lan.dgram, MSG_DONTWAIT, (struct sockaddr*)&from, &fl);
    if (n <= 0) {
      return io_wait_on(w, hvf_lan_io.fd, POLLIN, 0, hvf_lan_read);
    }
    if (hvf_lan.dgram[0] != 0xFF) {
      memcpy(hvf_lan.held, hvf_lan.dgram, (size_t)n);
      hvf_lan.held_len = (uint32_t)n;
      return (Term)(u32)n;
    }
    uint32_t whole = n > 12 ? hvf_lan_piece(from.sun_path, hvf_lan.dgram, (size_t)n) : 0;
    if (whole) {
      hvf_lan.held_len = whole;
      return (Term)(u32)whole;
    }
  }
}

static Term hvf_lan_taken(Env e, IoWork* w) {
  char b[64];
  while (read(hvf_lan_io.wake[0], b, sizeof b) > 0) {
  }
  if (hvf_lan.held_len) {
    return io_wait_on(w, hvf_lan_io.wake[0], POLLIN, 0, hvf_lan_taken);
  }
  return hvf_lan_read(e, w);
}

// Hvf.lan_recv() -> U32: once the frame held for the guest is released,
// parks until another VM sends one and holds it: its length. Parks for
// good without a LAN.
static Term hvf_lan_never(Env e, IoWork* w) {
  return io_wait_on(w, 0, 0, io_tick() + 3600000000000ull, hvf_lan_never);
}

Term hvf_lan_recv_run(Env e, Term* f, IoWork* w) {
  if (hvf_lan_io.fd < 0) {
    return hvf_lan_never(e, w);
  }
  return hvf_lan_taken(e, w);
}

// Hvf.lan_to_ram(iovs) -> U32: copies the held frame into the pieces of
// guest memory, in order. 0, or 0xFFFFFFFF when a piece leaves RAM.
Term hvf_lan_to_ram_run(Env e, Term* f, IoWork* w) {
  u64      nb;
  char*    b = io_cbuf(e, f[0], &nb, CID(Con));
  uint8_t* hva[HVF_MAX_IOVS];
  u64      len[HVF_MAX_IOVS];
  int      k = hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS);
  free(b);
  if (k < 0) {
    return (Term)HVF_ERR;
  }
  u64 at = 0;
  for (int i = 0; i < k && at < hvf_lan.held_len; i++) {
    u64 n = len[i] < hvf_lan.held_len - at ? len[i] : hvf_lan.held_len - at;
    memcpy(hva[i], hvf_lan.held + at, n);
    hvf_wrote(hva[i], n);
    at += n;
  }
  return (Term)0;
}

// Hvf.lan_release() -> U32: the held frame went to the guest (or was
// dropped): Hvf.lan_recv takes the next.
Term hvf_lan_release_run(Env e, Term* f, IoWork* w) {
  if (hvf_lan.held_len) {
    hvf_lan.held_len = 0;
    (void)!write(hvf_lan_io.wake[1], "x", 1);
  }
  return (Term)0;
}

// The control socket
// ==================
//
// --control PATH listens on a Unix socket; each connection sends one command
// line and gets one reply line (`echo pause | nc -U PATH`).

#include <sys/un.h>

static int  hvf_ctl_fd = -1;
static char hvf_ctl_path[1024]; // its socket's path (hvf_reexec_release removes it)
static int hvf_ctl_client = -1;

// Hvf.ctl_listen(path, mode) -> U32: listens on path, which Bend found
// free (src/vmm/hostfiles.bend, Files.listen), its socket given mode; 0, or
// an errno.
Term hvf_ctl_listen_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  struct sockaddr_un a = {0};
  a.sun_family = AF_UNIX;
  if (n >= sizeof a.sun_path) {
    free(path);
    return (Term)(u32)ENAMETOOLONG;
  }
  memcpy(a.sun_path, path, n + 1);
  free(path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd >= 0) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof a) != 0 || listen(fd, (int)(u32)f[2]) != 0) {
    int err = errno;
    if (fd >= 0) {
      close(fd);
    }
    return (Term)(u32)err;
  }
  chmod(a.sun_path, (mode_t)(u32)f[1]); // Files.private: this user alone
  fcntl(fd, F_SETFL, O_NONBLOCK);
  snprintf(hvf_ctl_path, sizeof hvf_ctl_path, "%s", a.sun_path);
  hvf_ctl_fd = fd;
  return (Term)0;
}

static Term hvf_ctl_line(Env e, IoWork* w);

// One client at a time: one that sends no full line within 5 s is dropped,
// so it cannot hold the control socket from the next.
static uint64_t hvf_ctl_deadline;
static uint64_t hvf_ctl_wait_ns = 5000000000ull; // Hvf.ctl_next's deadline (Clients.deadline_ms)

// How long a listener out of descriptors waits before it tries again
// (Clients.full_retry_ms, Hvf.accept_retry).
static uint64_t hvf_full_retry_ns = 100000000ull;

// Hvf.accept_retry(ms) -> U32: 0.
Term hvf_accept_retry_run(Env e, Term* f, IoWork* w) {
  hvf_full_retry_ns = (uint64_t)(u32)f[0] * 1000000ull;
  return (Term)0;
}

static int hvf_accept_full(int err) {
  return err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM;
}

static Term hvf_ctl_accept(Env e, IoWork* w) {
  int c = accept(hvf_ctl_fd, NULL, NULL);
  if (c < 0) {
    // out of descriptors the listener stays readable: wait, don't spin
    return hvf_accept_full(errno) ? io_wait_on(w, 0, 0, io_tick() + hvf_full_retry_ns, hvf_ctl_accept)
                                  : io_wait_on(w, hvf_ctl_fd, POLLIN, 0, hvf_ctl_accept);
  }
  fcntl(c, F_SETFD, FD_CLOEXEC);
  fcntl(c, F_SETFL, O_NONBLOCK);
  hvf_ctl_client   = c;
  hvf_ctl_deadline = io_tick() + hvf_ctl_wait_ns;
  w->made          = 0;
  return hvf_ctl_line(e, w);
}

// Reads one line from the client into w->data after its status byte: 0, or
// 1 when HVF_CTL_LINE bytes came with no end of line.
#define HVF_CTL_LINE 1024
static Term hvf_ctl_line(Env e, IoWork* w) {
  char ch;
  for (;;) {
    ssize_t k = read(hvf_ctl_client, &ch, 1);
    if (k < 0 && errno == EAGAIN) {
      if (io_tick() >= hvf_ctl_deadline) {
        close(hvf_ctl_client);
        hvf_ctl_client = -1;
        return hvf_ctl_accept(e, w);
      }
      return io_wait_on(w, hvf_ctl_client, POLLIN, hvf_ctl_deadline, hvf_ctl_line);
    }
    if (k <= 0 || ch == '\n') {
      break;
    }
    if (w->made >= HVF_CTL_LINE) {
      w->data[0] = 1;
      break;
    }
    w->data[1 + w->made++] = ch;
  }
  Term t = io_list(e, w->data, 1 + (u64)w->made);
  free(w->data);
  return t;
}

// Hvf.ctl_next() -> List<U32>: parks until a client connects and sends a
// line; [0, the line's bytes...], [1, ...] for a line cut at HVF_CTL_LINE
// bytes, or [2] with no control socket (src/vmm/control.bend, Ctl.frame).
// The client stays open for Hvf.ctl_reply.
Term hvf_ctl_next_run(Env e, Term* f, IoWork* w) {
  hvf_ctl_wait_ns = (uint64_t)(u32)f[0] * 1000000ull;
  if (hvf_ctl_fd < 0) {
    uint32_t none = 2;
    return hvf_words(e, &none, 1);
  }
  w->data    = io_mem(malloc(1 + HVF_CTL_LINE));
  w->data[0] = 0;
  return hvf_ctl_accept(e, w);
}

// Hvf.ctl_reply(text) -> U32: answers the client with a line and closes it.
Term hvf_ctl_reply_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* text = io_cstr(e, f[0], &n);
  if (hvf_ctl_client >= 0) {
    fcntl(hvf_ctl_client, F_SETFL, 0);
    (void)!write(hvf_ctl_client, text, n);
    (void)!write(hvf_ctl_client, "\n", 1);
    close(hvf_ctl_client);
    hvf_ctl_client = -1;
  }
  free(text);
  return (Term)0;
}

// vsock over Unix sockets
// ========================
//
// Guest-initiated: the guest's connection to host port P becomes a
// connection to the Unix socket "<base>_P" (Hvf.unix_connect, then the
// tcp_* effects on the same table). Host-initiated: clients connect to
// "<base>" and send "CONNECT <port>\n" (Firecracker's convention);
// Hvf.vsock_accept answers [conn, port] for each.

static int      hvf_vs_fd = -1;
static char     hvf_vs_base[1024];

// Hvf.vsock_base() -> String: the --vsock base path.
Term hvf_vsock_base_run(Env e, Term* f, IoWork* w) {
  return io_str(e, hvf_vs_base, strlen(hvf_vs_base));
}
static uint32_t hvf_vs_next = 0x80000000u;
// vsock's Unix sockets: macOS gives them a send buffer of a few KiB, so
// guest data would leave a few KiB per wake; 1 MiB lets it stream.
static void hvf_unix_buf(int fd) {
  int sz = 1 << 20;
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
}


// Hvf.unix_connect(key, path) -> U32: a non-blocking Unix-socket connect
// filed under key; 0, or an errno.
Term hvf_unix_connect_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[1], &n);
  struct sockaddr_un a = {0};
  a.sun_family = AF_UNIX;
  if (n >= sizeof a.sun_path) {
    free(path);
    return (Term)(u32)ENAMETOOLONG;
  }
  memcpy(a.sun_path, path, n + 1);
  free(path);
  if (!hvf_fd_has(1)) {
    return (Term)(u32)EMFILE;
  }
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd >= 0) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  if (fd < 0) {
    return (Term)(u32)errno;
  }
  fcntl(fd, F_SETFL, O_NONBLOCK);
  int one = 1;
#ifdef SO_NOSIGPIPE
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  hvf_unix_buf(fd);
  if (connect(fd, (struct sockaddr*)&a, sizeof a) != 0 && errno != EINPROGRESS) {
    int err = errno;
    close(fd);
    return (Term)(u32)err;
  }
  if (!hvf_sock_new((u32)f[0], 0, fd, 1)) {
    close(fd);
    return (Term)(u32)EMFILE;
  }
  return (Term)0;
}

// Hvf.vsock_listen(path, mode) -> U32: listens on path, which Bend found
// free (Files.listen), its socket given mode; 0, or an errno.
Term hvf_vsock_listen_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  struct sockaddr_un a = {0};
  a.sun_family = AF_UNIX;
  if (n >= sizeof a.sun_path) {
    free(path);
    return (Term)(u32)ENAMETOOLONG;
  }
  memcpy(a.sun_path, path, n + 1);
  snprintf(hvf_vs_base, sizeof hvf_vs_base, "%s", path);
  free(path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd >= 0) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof a) != 0 || listen(fd, (int)(u32)f[2]) != 0) {
    int err = errno;
    if (fd >= 0) {
      close(fd);
    }
    return (Term)(u32)err;
  }
  chmod(a.sun_path, (mode_t)(u32)f[1]); // Files.private: this user alone
  fcntl(fd, F_SETFL, O_NONBLOCK);
  hvf_vs_fd = fd;
  return (Term)0;
}

static Term hvf_vs_line(Env e, IoWork* w);

static uint64_t hvf_vs_deadline;
static uint64_t hvf_vs_wait_ns = 5000000000ull; // Hvf.vsock_accept's deadline (Clients.deadline_ms)

static Term hvf_vs_accept(Env e, IoWork* w) {
  int c = accept(hvf_vs_fd, NULL, NULL);
  if (c < 0) {
    return hvf_accept_full(errno) ? io_wait_on(w, 0, 0, io_tick() + hvf_full_retry_ns, hvf_vs_accept)
                                  : io_wait_on(w, hvf_vs_fd, POLLIN, 0, hvf_vs_accept);
  }
  fcntl(c, F_SETFD, FD_CLOEXEC);
  fcntl(c, F_SETFL, O_NONBLOCK);
  int one = 1;
#ifdef SO_NOSIGPIPE
  setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  hvf_unix_buf(c);
  w->hand         = c;
  w->made         = 0;
  hvf_vs_deadline = io_tick() + hvf_vs_wait_ns;
  return hvf_vs_line(e, w);
}

// A client whose line Bend is reading (Hvf.vsock_file files or closes it).
static int hvf_vs_client = -1;

// Reads the client's one line: [1, its bytes...] (src/vmm/clients.bend
// reads the port it names).
static Term hvf_vs_line(Env e, IoWork* w) {
  int  c = (int)w->hand;
  char ch;
  for (;;) {
    ssize_t k = read(c, &ch, 1);
    if (k < 0 && errno == EAGAIN) {
      // a client that sends no line within the deadline is dropped (as on
      // the control socket), so it cannot hold the listener
      if (io_tick() >= hvf_vs_deadline) {
        close(c);
        w->made = 0;
        return hvf_vs_accept(e, w);
      }
      return io_wait_on(w, c, POLLIN, hvf_vs_deadline, hvf_vs_line);
    }
    if (k <= 0 || ch == '\n' || w->made >= 63) {
      break;
    }
    w->data[1 + w->made++] = ch;
  }
  hvf_vs_client = c;
  w->data[0]    = 1;
  Term t        = io_list(e, w->data, 1 + (u64)w->made);
  free(w->data);
  return t;
}

// Hvf.vsock_file(port_ok) -> U32: files the client whose line was read as a
// new vsock connection (its number), or closes it (0xFFFFFFFF).
Term hvf_vsock_file_run(Env e, Term* f, IoWork* w) {
  int c         = hvf_vs_client;
  hvf_vs_client = -1;
  if (c < 0) {
    return (Term)HVF_ERR;
  }
  uint32_t conn = hvf_vs_next++;
  if (!(u32)f[0] || !hvf_sock_new(conn ^ 0x40000000u, 0, c, 1)) {
    close(c);
    return (Term)HVF_ERR;
  }
  return (Term)conn;
}

// Hvf.vsock_accept(deadline_ms) -> List<U32>: parks until a host client
// sends its line (within deadline_ms of connecting): [1, the line's
// bytes...]; [] without a listener.
Term hvf_vsock_accept_run(Env e, Term* f, IoWork* w) {
  if (hvf_vs_fd < 0) {
    return term_pak(CID(Nil), 0);
  }
  hvf_vs_wait_ns = (uint64_t)(u32)f[0] * 1000000ull;
  w->data        = io_mem(malloc(65));
  w->made        = 0;
  return hvf_vs_accept(e, w);
}

// Port forwarding
// ===============
//
// --forward [ADDR:]HOSTPORT:GUESTPORT: a listening TCP socket per forward.
// Each accepted socket goes into the NAT's socket table under a fresh
// connection id, from 0x20000000 up (the NAT numbers the guest's own
// connections from 0; vsock keys start at 0x40000000), and the Bend side
// tells the NAT (V.TcpIncoming). From there the tcp_* effects serve it.

#define HVF_MAX_FWDS 16
static int      hvf_fwd_fd[HVF_MAX_FWDS]; // the listener's fd + 1 (0: none)
static uint32_t hvf_fwd_next = 0x20000000u;

// Hvf.err_text(code) -> String: an errno's message.
Term hvf_err_text_run(Env e, Term* f, IoWork* w) {
  const char* t = strerror((int)(u32)f[0]);
  return io_str(e, t, strlen(t));
}

// Hvf.fwd_listen(idx, addr, port) -> U32: listens on the IPv4 address addr,
// TCP port port, as forward idx; 0, or an errno (EINVAL: a bad address,
// port or idx; EADDRINUSE: the port is taken).
Term hvf_fwd_listen_run(Env e, Term* f, IoWork* w) {
  u32            idx  = (u32)f[0];
  u32            port = (u32)f[2];
  u64            n;
  char*          addr = io_cstr(e, f[1], &n);
  struct in_addr ia;
  int            ok = inet_pton(AF_INET, addr, &ia) == 1;
  free(addr);
  if (!ok || idx >= HVF_MAX_FWDS || hvf_fwd_fd[idx] || port == 0 || port > 65535) {
    return (Term)(u32)EINVAL;
  }
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd >= 0) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  if (fd < 0) {
    return (Term)(u32)errno;
  }
  // a restarted VMM binds again over its old connections in TIME_WAIT; a
  // socket that listens on the port still makes bind fail
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a = {0};
  a.sin_family         = AF_INET;
  a.sin_port           = htons((uint16_t)port);
  a.sin_addr           = ia;
  if (bind(fd, (struct sockaddr*)&a, sizeof a) != 0 || listen(fd, (int)(u32)f[3]) != 0) {
    int err = errno;
    close(fd);
    return (Term)(u32)err;
  }
  fcntl(fd, F_SETFL, O_NONBLOCK);
  hvf_fwd_fd[idx] = fd + 1;
  return (Term)0;
}

// A connection id no socket in the table has.
static uint32_t hvf_fwd_id(void) {
  for (;;) {
    uint32_t id  = hvf_fwd_next;
    hvf_fwd_next = id == 0x3fffffffu ? 0x20000000u : id + 1;
    if (!hvf_sock(id, 0)) {
      return id;
    }
  }
}

static Term hvf_fwd_accept_more(Env e, IoWork* w) {
  int lfd = hvf_fwd_fd[w->made] - 1;
  for (;;) {
    int c = accept(lfd, NULL, NULL);
    if (c < 0) {
      int err = errno;
      if (err == EINTR) {
        continue;
      }
      // nothing to accept (or a client gone already): wait for the next;
      // anything else (out of descriptors, memory) leaves the listener
      // readable, so wait (Clients.full_retry_ms) rather than spin
      if (err == EAGAIN || err == EWOULDBLOCK || err == ECONNABORTED) {
        return io_wait_on(w, lfd, POLLIN, 0, hvf_fwd_accept_more);
      }
      return io_wait_on(w, 0, 0, io_tick() + hvf_full_retry_ns, hvf_fwd_accept_more);
    }
    fcntl(c, F_SETFD, FD_CLOEXEC);
    fcntl(c, F_SETFL, O_NONBLOCK);
    int one = 1;
#ifdef SO_NOSIGPIPE
    setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    uint32_t conn = hvf_fwd_id();
    // past the descriptor budget (hvf_fd_has) the client is closed at once
    if (!hvf_sock_new(conn, 0, c, 3)) {
      close(c);
      continue;
    }
    if (hvf_trace) {
      fprintf(stderr, "[trace] forward %d: connection %u\n", (int)w->made, conn);
    }
    return (Term)conn;
  }
}

// Hvf.fwd_accept(idx) -> U32: parks until a client connects to forward idx;
// its connection id, filed in the socket table (HVF_ERR without a listener).
Term hvf_fwd_accept_run(Env e, Term* f, IoWork* w) {
  u32 idx = (u32)f[0];
  if (idx >= HVF_MAX_FWDS || !hvf_fwd_fd[idx]) {
    return (Term)HVF_ERR;
  }
  w->made = idx;
  return hvf_fwd_accept_more(e, w);
}

// Before a reset's exec, every descriptor past stderr is closed here, the
// Unix sockets' files removed first (as an exit removes them). Close-on-exec
// alone is not enough on macOS: the old image's threads end after the new
// image starts, and one still parked on a descriptor (a LAN read, a disk
// read) keeps its file open meanwhile, so the new image found its own LAN
// socket alive (EADDRINUSE) and its writable disk locked. A long teardown
// makes that window wide (bend-vk8s: a 2 GiB guest after a hibernate, its
// RAM a file mapping). close() waits for such a thread to let go.
static void hvf_reexec_release(void) {
  if (hvf_lan_io.fd >= 0) {
    hvf_lan_leave();
  }
  if (hvf_ctl_fd >= 0) {
    unlink(hvf_ctl_path);
  }
  if (hvf_vs_fd >= 0) {
    unlink(hvf_vs_base);
  }
  struct rlimit r;
  int           top = getrlimit(RLIMIT_NOFILE, &r) == 0 && r.rlim_cur < 65536 ? (int)r.rlim_cur : 65536;
#ifdef __APPLE__
  struct proc_fdinfo fds[4096];
  int                k = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, sizeof fds);
  if (k > 0 && k < (int)sizeof fds) {
    for (int i = 0; i < k / (int)PROC_PIDLISTFD_SIZE; i++) {
      if (fds[i].proc_fd > 2) {
        close(fds[i].proc_fd);
      }
    }
    return;
  }
#endif
  for (int fd = 3; fd < top; fd++) {
    close(fd);
  }
}

// UEFI flash
// ==========
//
// --firmware maps the firmware image as flash bank 0 at guest address 0,
// read-only and executable (it runs in place), padded to 64 MiB with 0xFF.
// Bank 1, the variable store, is 64 MiB of host memory at 0x0400_0000,
// loaded from --vars when given (and written back to it as the guest
// programs it) and erased (0xFF) otherwise. src/dev/pflash.bend models its
// command set; this side holds the bytes and maps them into the guest
// read-only while the bank reads as an array (Hvf.flash op 3).

#define HVF_FLASH_SIZE  0x4000000ull
#define HVF_FLASH1_BASE 0x4000000ull

static uint8_t* hvf_flash0;
static uint8_t* hvf_flash1;
static int      hvf_vars_fd = -1;
static int      hvf_flash1_mapped;

// Reads a file into a 64 MiB 0xFF-filled buffer; 0, or an errno.
static int hvf_flash_file(const char* path, uint8_t* to) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return errno;
  }
  ssize_t k, at = 0;
  while (at < (ssize_t)HVF_FLASH_SIZE && (k = read(fd, to + at, HVF_FLASH_SIZE - at)) > 0) {
    at += k;
  }
  close(fd);
  return k < 0 ? EIO : 0;
}

// Hvf.fw_load(code, vars) -> U32: 0, or a step code (1 code file, 2 vars
// file, 3 mapping).
Term hvf_fw_load_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* code = io_cstr(e, f[0], &n);
  char* vars = io_cstr(e, f[1], &n);
  hvf_flash0 = mmap(NULL, HVF_FLASH_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  hvf_flash1 = mmap(NULL, HVF_FLASH_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  int rc = 0;
  if (hvf_flash0 == MAP_FAILED || hvf_flash1 == MAP_FAILED) {
    rc = 3;
  } else {
    memset(hvf_flash0, 0xFF, HVF_FLASH_SIZE);
    memset(hvf_flash1, 0xFF, HVF_FLASH_SIZE);
    if (hvf_flash_file(code, hvf_flash0) != 0) {
      rc = 1;
    } else if (vars[0] && (hvf_flash_file(vars, hvf_flash1) != 0 || (hvf_vars_fd = open(vars, O_RDWR)) < 0)) {
      rc = 2;
    } else if (vmb_map(hvf_flash0, 0, HVF_FLASH_SIZE, VMB_R | VMB_X) != 0
               || vmb_map(hvf_flash1, HVF_FLASH1_BASE, HVF_FLASH_SIZE, VMB_R) != 0) {
      rc = 3;
    } else {
      hvf_flash1_mapped = 1;
    }
  }
  free(code);
  free(vars);
  return (Term)(u32)rc;
}

// Program memory
// ==============
//
// --pmem maps a file into the guest's physical memory, read-only. The guest
// runs programs from it in place, so they take no guest RAM: their pages are
// the host's cache of the file, which it shares between VMs and drops when it
// needs the memory. Hypervisor.framework refuses a shared read-only mapping;
// a private one that nobody writes is the same pages. The device model never
// reads this memory: a virtio buffer in it is refused as one outside RAM.

#define HVF_PMEM_UNIT 0x200000ull

static u32 hvf_pmem_units;

// Hvf.pmem(path, hi, lo) -> U32 (host/hvf.bend).
Term hvf_pmem_run(Env e, Term* f, IoWork* w) {
  u64      n;
  char*    path = io_cstr(e, f[0], &n);
  uint64_t gpa  = (uint64_t)(u32)f[1] << 32 | (u32)f[2];
  if (path[0] && !hvf_pmem_units) {
    int         fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size % HVF_PMEM_UNIT == 0
        && (uint64_t)st.st_size <= 1ull << 34) {
      void* m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
      if (m != MAP_FAILED && vmb_map(m, gpa, (uint64_t)st.st_size, VMB_R | VMB_X) == 0) {
        hvf_pmem_units = (u32)((uint64_t)st.st_size / HVF_PMEM_UNIT);
      }
    }
    if (fd >= 0) {
      close(fd);
    }
  }
  free(path);
  return (Term)hvf_pmem_units;
}

// Persists [off, off+len) of bank 1 to the --vars file.
static void hvf_flash_sync(uint64_t off, uint64_t len) {
  if (hvf_vars_fd >= 0 && pwrite(hvf_vars_fd, hvf_flash1 + off, len, (off_t)off) != (ssize_t)len) {
    fprintf(stderr, "bend-vmm: cannot write the UEFI variables back\n");
  }
}

// Hvf.flash(op, a, b, bytes) -> U32 on bank 1: op 0 reads b bytes at a
// (little-endian), 1 writes bytes at a, 2 erases b bytes at a, 3 maps the
// bank into the guest read-only (a = 1) or unmaps it (a = 0).
Term hvf_flash_run(Env e, Term* f, IoWork* w) {
  u32 op = (u32)f[0], a = (u32)f[1], b = (u32)f[2];
  if (!hvf_flash1) {
    return (Term)(u32)0xFFFFFFFFu;
  }
  switch (op) {
    case 0: {
      u32 v = 0;
      if (a < HVF_FLASH_SIZE && b <= 4 && a + b <= HVF_FLASH_SIZE) {
        memcpy(&v, hvf_flash1 + a, b);
      }
      return (Term)v;
    }
    case 1: {
      u64   n;
      char* buf = io_cbuf(e, f[3], &n, CID(Con));
      if (buf && a < HVF_FLASH_SIZE && n <= HVF_FLASH_SIZE - a) {
        memcpy(hvf_flash1 + a, buf, n);
        hvf_flash_sync(a, n);
      }
      free(buf);
      return (Term)0;
    }
    case 2:
      if (a < HVF_FLASH_SIZE && b <= HVF_FLASH_SIZE - a) {
        memset(hvf_flash1 + a, 0xFF, b);
        hvf_flash_sync(a, b);
      }
      return (Term)0;
    case 3:
      if (a && !hvf_flash1_mapped) {
        hvf_flash1_mapped = vmb_map(hvf_flash1, HVF_FLASH1_BASE, HVF_FLASH_SIZE, VMB_R) == 0;
      } else if (!a && hvf_flash1_mapped) {
        hvf_flash1_mapped = vmb_unmap(HVF_FLASH1_BASE, HVF_FLASH_SIZE) != 0;
      }
      return (Term)0;
  }
  return (Term)0;
}

// The framebuffer and the display window
// =======================================
//
// --display WxH maps 16 MiB of host memory at the guest's framebuffer
// address (src/vmm/layout.bend), which the device tree describes as a
// simple-framebuffer. Hvf.fb_present shows it in a window opened with Bend's
// Window.open: Metal reads the guest's pixels straight from that memory (a
// no-copy buffer) and blits them to the window's drawable, then the window's
// events come back as Bend Events.

static uint8_t* hvf_fb;
static uint32_t hvf_fb_w, hvf_fb_h;
#define HVF_FB_BASE 0x10000000ull
#define HVF_FB_SIZE 0x1000000ull

// Hvf.fb_init(width, height) -> U32: 0, or a step code.
Term hvf_fb_init_run(Env e, Term* f, IoWork* w) {
  uint32_t fw = (u32)f[0], fh = (u32)f[1];
  if (fw == 0 || fh == 0 || (uint64_t)fw * fh * 4 > HVF_FB_SIZE) {
    return (Term)1;
  }
  hvf_fb = mmap(NULL, HVF_FB_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  if (hvf_fb == MAP_FAILED) {
    hvf_fb = NULL;
    return (Term)2;
  }
  if (vmb_map(hvf_fb, HVF_FB_BASE, HVF_FB_SIZE, VMB_R | VMB_W) != 0) {
    return (Term)3;
  }
  hvf_fb_w = fw;
  hvf_fb_h = fh;
  return (Term)0;
}

// Hvf.fb_dump(path, mode) -> U32: writes the framebuffer as a binary PPM
// (P6) to a new file of mode (Files.private); 0, or an errno.
Term hvf_fb_dump_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  if (!hvf_fb) {
    free(path);
    return (Term)(u32)ENODEV;
  }
  int   ofd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, (mode_t)(u32)f[1]); // Files.private
  FILE* out = ofd >= 0 ? fdopen(ofd, "wb") : NULL;
  if (!out && ofd >= 0) {
    close(ofd);
  }
  free(path);
  if (!out) {
    return (Term)(u32)errno;
  }
  fprintf(out, "P6\n%u %u\n255\n", hvf_fb_w, hvf_fb_h);
  for (uint32_t y = 0; y < hvf_fb_h; y++) {
    for (uint32_t x = 0; x < hvf_fb_w; x++) {
      const uint8_t* p = hvf_fb + ((size_t)y * hvf_fb_w + x) * 4; // B G R A
      fputc(p[2], out);
      fputc(p[1], out);
      fputc(p[0], out);
    }
  }
  int err = ferror(out) ? EIO : 0;
  fclose(out);
  return (Term)(u32)err;
}

#if defined(__OBJC__) && defined(CID(Window.frame))

#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#import <objc/runtime.h>

// Events as Bend's Window.frame answers them (HVF_EV words each: the
// constructor id and its fields, a Tool inline); Bend's window.c is spliced
// after this file, so its WinQueue and window_list are not visible here:
// HvfWinQueue mirrors the head of WinQueue, the view's ivar q.
#define HVF_EV 13
typedef struct {
  u32* evs;
  u32  n;
  u32  cap;
} HvfWinQueue;

// The window view's event queue, once its layout is checked against
// HvfWinQueue (the ivar's type encoding names the fields); NULL, said once
// on stderr, when this Bend's window keeps its events otherwise: the window
// then takes no keys or pointer (screendump, type and pointer still work).
static Ivar hvf_win_queue(NSView* view) {
  static int checked, ok;
  Ivar       iv = class_getInstanceVariable([view class], "q");
  if (!checked) {
    const char* enc    = iv ? ivar_getTypeEncoding(iv) : NULL;
    const char* expect = "{?=\"evs\"^I\"n\"I\"cap\"I";
    ok                 = enc && strncmp(enc, expect, strlen(expect)) == 0;
    checked            = 1;
    if (!ok) {
      fprintf(stderr, "bend-vmm: this Bend's window keeps its events in a form the host does not know (%s);"
                      " the window takes no input\n", enc ? enc : "no queue");
    }
  }
  return ok ? iv : NULL;
}

static Term hvf_event(Env e, const u32* ev) {
  if (ev[0] == CID(Text)) {
    const char* s = (const char*)(ev + 1);
    return io_box(e, CID(Text), io_str(e, s, strnlen(s, 16)));
  }
  u32 n = cid_arity(ev[0]);
  if (n <= 1) {
    return term_pak(ev[0], n == 0 ? 0 : ev[1]);
  }
  u64 l = heap_alloc(e, cls_fit(n));
  for (u32 j = 0; j < n; j += 1) {
    e.mem[l + j] = ev[1 + j];
  }
  return term_ctr(ev[0], l);
}

static Term hvf_events(Env e, const u32* p, u64 n) {
  Term list = term_pak(CID(Nil), 0);
  for (u64 i = n; i > 0; i -= 1) {
    list = io_node(e, CID(Con), hvf_event(e, p + HVF_EV * (i - 1)), list);
  }
  return list;
}

static id<MTLBuffer>       hvf_fb_buf;
static id<MTLCommandQueue> hvf_fb_que;

// Hvf.fb_present(window) -> Window & List<Event>: shows the framebuffer in
// the window and answers the events since the last call.
Term hvf_fb_present_run(Env e, Term* f, IoWork* w) {
  intptr_t at = (intptr_t)io_hand_v(f[0]);
  Term     list;
  @autoreleasepool {
    for (;;) {
      NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:NSDate.distantPast
        inMode:NSDefaultRunLoopMode dequeue:YES];
      if (ev == nil) {
        break;
      }
      [NSApp sendEvent:ev];
    }
    NSWindow*     win   = (__bridge NSWindow*)(void*)at;
    NSView*       view  = win.contentView;
    CAMetalLayer* layer = (CAMetalLayer*)view.layer;
    if (hvf_fb) {
      id<MTLDevice> dev = layer.device;
      if (hvf_fb_buf == nil) {
        layer.displaySyncEnabled = NO;
        hvf_fb_buf = [dev newBufferWithBytesNoCopy:hvf_fb length:HVF_FB_SIZE
          options:MTLResourceStorageModeShared deallocator:nil];
        hvf_fb_que = [dev newCommandQueue];
      }
      id<CAMetalDrawable> d = [layer nextDrawable];
      if (d != nil && hvf_fb_buf != nil) {
        id<MTLCommandBuffer>      cb = [hvf_fb_que commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        uint32_t                  cw = (uint32_t)d.texture.width < hvf_fb_w ? (uint32_t)d.texture.width : hvf_fb_w;
        uint32_t                  ch = (uint32_t)d.texture.height < hvf_fb_h ? (uint32_t)d.texture.height : hvf_fb_h;
        [bl copyFromBuffer:hvf_fb_buf sourceOffset:0 sourceBytesPerRow:hvf_fb_w * 4
          sourceBytesPerImage:(NSUInteger)hvf_fb_w * 4 * hvf_fb_h sourceSize:MTLSizeMake(cw, ch, 1)
          toTexture:d.texture destinationSlice:0 destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding];
        [cb presentDrawable:d];
        [cb commit];
      }
    }
    Ivar iv = hvf_win_queue(view);
    if (iv == NULL) {
      list = term_pak(CID(Nil), 0);
    } else {
      HvfWinQueue* q = (HvfWinQueue*)((char*)(__bridge void*)view + ivar_getOffset(iv));
      list           = hvf_events(e, q->evs, q->n);
      q->n           = 0;
    }
  }
  return io_tup(e, io_hand(at), list);
}

#endif

// Hvf.out_limits(backlog, batch_us) -> U32: console output's limits
// (src/dev/conlog.bend: Out.backlog, Out.batch_us). 0.
Term hvf_out_limits_run(Env e, Term* f, IoWork* w) {
  pthread_mutex_lock(&hvf_con.mu);
  hvf_con.max = (size_t)(u32)f[0];
  hvf_con.us  = (useconds_t)(u32)f[1];
  pthread_mutex_unlock(&hvf_con.mu);
  return (Term)0;
}

// Hvf.tty_mode(raw, crlf) -> U32: what a terminal console becomes
// (src/dev/escape.bend: Esc.raw_input, Esc.out_crlf). 0.
Term hvf_tty_mode_run(Env e, Term* f, IoWork* w) {
  hvf_tty_in_raw = (u32)f[0] != 0;
  hvf_tty_crlf   = (u32)f[1] != 0;
  return (Term)0;
}

// Hvf.sock_path_max() -> U32: the bytes a Unix socket's path may have (its
// address field less the closing 0); Bend checks paths against it
// (Files.sock_path_fits).
Term hvf_sock_path_max_run(Env e, Term* f, IoWork* w) {
  struct sockaddr_un a;
  return (Term)(u32)(sizeof a.sun_path - 1);
}

// Fault injection for tests (Hvf.disk_copy): BEND_VMM_SHORT_IO=N lets an
// attempt move at most N bytes, and every third one fails with EINTR (a cap
// of 0 left: hvf_disk_copy_run takes it as EINTR). Unset: no cap.
static u64 hvf_short_cap(void) {
  if (hvf_dshort.lim < 0) {
    const char* s  = getenv("BEND_VMM_SHORT_IO");
    hvf_dshort.lim = s ? strtoll(s, NULL, 10) : 0;
  }
  return hvf_dshort.lim <= 0 ? UINT64_MAX : ++hvf_dshort.calls % 3 == 0 ? 0 : (u64)hvf_dshort.lim;
}

// Hvf.disk_short(disk) -> List<U32>: what the last attempt that fell short
// did: [bytes moved, errno (0: none; with nothing moved, the end of the
// file)].
Term hvf_disk_short_run(Env e, Term* f, IoWork* w) {
  u32      d     = (u32)f[0];
  uint32_t ws[2] = {d < HVF_MAX_DISKS ? hvf_dshort.moved[d] : 0, d < HVF_MAX_DISKS ? hvf_dshort.err[d] : EBADF};
  return hvf_words(e, ws, 2);
}

// Hvf.disk_mark(disk) -> U32: latches a failure for Hvf.disk_status. 0.
Term hvf_disk_mark_run(Env e, Term* f, IoWork* w) {
  hvf_disk_mark(f[0], (Term)HVF_ERR);
  return (Term)0;
}

// Disk snapshots (src/vmm/disksnap.bend plans them; these act)
// ==============================================================

#ifdef __APPLE__
#include <sys/clonefile.h>
#include <copyfile.h>
#else
#include <linux/fs.h>
#endif

// Hvf.args() -> List<String>: this program's arguments as Hvf.set_args
// gave them.
Term hvf_args_run(Env e, Term* f, IoWork* w) {
  Term   xs = term_pak(CID(Nil), 0);
  size_t starts[4096], k = 0;
  for (size_t i = 0; i < hvf_arglen && k < 4096; i += strnlen(hvf_argbuf + i, hvf_arglen - i) + 1) {
    starts[k++] = i;
  }
  while (k > 0) {
    k--;
    const char* a = hvf_argbuf + starts[k];
    xs = io_node(e, CID(Con), io_str(e, a, strnlen(a, hvf_arglen - starts[k])), xs);
  }
  return xs;
}

#ifndef __APPLE__
// The bytes of one file into another, from the start (when it cannot clone).
static int hvf_copy_fd(int s, int d, off_t size) {
  off_t at = 0;
  while (at < size) {
    ssize_t k = copy_file_range(s, &at, d, NULL, (size_t)(size - at), 0);
    if (k < 0 && errno == EINTR) {
      continue;
    }
    if (k < 0 && (errno == EXDEV || errno == ENOSYS || errno == EOPNOTSUPP || errno == EINVAL)) {
      char    buf[1 << 16];
      ssize_t r = pread(s, buf, sizeof buf, at);
      if (r < 0 && errno == EINTR) {
        continue;
      }
      if (r <= 0 || pwrite(d, buf, (size_t)r, at) != r) {
        return r < 0 ? errno : EIO;
      }
      at += r;
      continue;
    }
    if (k <= 0) {
      return k < 0 ? errno : EIO;
    }
  }
  return 0;
}
#endif

// Hvf.clone(from, to, copy) -> U32: makes to a copy of the file from (to is
// replaced; neither is followed through a symlink): a copy-on-write clone
// (clonefile on APFS, FICLONE on btrfs and XFS), or with copy a plain copy
// where the file system cannot clone. 0, or an errno.
Term hvf_clone_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* from = io_cstr(e, f[0], &n);
  char* to   = io_cstr(e, f[1], &n);
  int   copy = (u32)f[2] != 0, err = 0;
  unlink(to);
#ifdef __APPLE__
  if (clonefile(from, to, CLONE_NOFOLLOW) != 0) {
    err = errno;
    if (copy && (err == ENOTSUP || err == EXDEV)) {
      err = copyfile(from, to, NULL, COPYFILE_DATA | COPYFILE_STAT | COPYFILE_NOFOLLOW) == 0 ? 0 : errno;
    }
  }
#else
  struct stat st;
  int         s = open(from, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  int         d = s >= 0 && fstat(s, &st) == 0 ? open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, st.st_mode & 0777) : -1;
  if (s < 0 || d < 0) {
    err = errno;
  } else if (ioctl(d, FICLONE, s) != 0) {
    err = errno;
    if (copy && (err == EOPNOTSUPP || err == EXDEV || err == EINVAL || err == ENOTTY)) {
      err = hvf_copy_fd(s, d, st.st_size);
    }
  }
  if (!err && fsync(d) != 0) {
    err = errno;
  }
  if (s >= 0) {
    close(s);
  }
  if (d >= 0) {
    close(d);
  }
#endif
  if (err) {
    unlink(to);
  }
  free(from);
  free(to);
  return (Term)(u32)err;
}

// Hvf.remove(path) -> U32: removes a file (not through a symlink's
// target). 0, or an errno.
Term hvf_remove_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  int   err  = unlink(path) != 0 ? errno : 0;
  free(path);
  return (Term)(u32)err;
}

// The client side of the control socket and VM folders (host/api.bend:
// bend-vmm snapshot, restore, status ...; src/vmm/cmds.bend decides)
// ===================================================================

// Hvf.ctl_call(path, line, ms) -> List<U32>: sends one line to the control
// socket at path and answers [0, reply bytes...] (the reply line without
// its newline), or [1, errno] when it cannot connect (ENOENT: no socket
// there; ECONNREFUSED: nobody listens, the VM is not running), or [2] when
// no reply came within ms.
Term hvf_ctl_call_run(Env e, Term* f, IoWork* w) {
  u64                n;
  char*              path = io_cstr(e, f[0], &n);
  char*              line = io_cstr(e, f[1], &n);
  int                ms   = (int)(u32)f[2];
  struct sockaddr_un a    = {0};
  a.sun_family            = AF_UNIX;
  uint32_t err[2]         = {1, ENAMETOOLONG};
  HvfWords out            = {0};
  int      fd             = -1;
  if (strlen(path) >= sizeof a.sun_path) {
    goto fail;
  }
  memcpy(a.sun_path, path, strlen(path) + 1);
  fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0 || connect(fd, (struct sockaddr*)&a, sizeof a) != 0) {
    err[1] = (uint32_t)errno;
    goto fail;
  }
  size_t len = strlen(line);
  if (write(fd, line, len) != (ssize_t)len || write(fd, "\n", 1) != 1) {
    err[1] = (uint32_t)errno;
    goto fail;
  }
  hvf_w(&out, 0);
  for (;;) {
    struct pollfd p = {fd, POLLIN, 0};
    int           r = poll(&p, 1, ms);
    if (r < 0 && errno == EINTR) {
      continue;
    }
    if (r <= 0) {
      free(out.w);
      close(fd);
      free(path);
      free(line);
      uint32_t t = 2;
      return hvf_words(e, &t, 1);
    }
    char    b[256];
    ssize_t k = read(fd, b, sizeof b);
    if (k <= 0) {
      break;
    }
    int nl = 0;
    for (ssize_t i = 0; i < k; i++) {
      if (b[i] == '\n') {
        nl = 1;
        break;
      }
      hvf_w(&out, (uint8_t)b[i]);
    }
    if (nl) {
      break;
    }
  }
  close(fd);
  free(path);
  free(line);
  return hvf_fs_done(e, &out);
fail:
  if (fd >= 0) {
    close(fd);
  }
  free(path);
  free(line);
  return hvf_words(e, err, 2);
}

// Hvf.ls(dir) -> List<String>: the names in a directory, but . and .. ([]
// when it cannot be read).
Term hvf_ls_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  DIR*  d    = opendir(path);
  free(path);
  Term xs = term_pak(CID(Nil), 0);
  if (!d) {
    return xs;
  }
  struct dirent* de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) {
      xs = io_node(e, CID(Con), io_str(e, de->d_name, strlen(de->d_name)), xs);
    }
  }
  closedir(d);
  return xs;
}

// Hvf.rmdir(path) -> U32: removes an empty directory. 0, or an errno.
Term hvf_rmdir_run(Env e, Term* f, IoWork* w) {
  u64   n;
  char* path = io_cstr(e, f[0], &n);
  int   err  = rmdir(path) != 0 ? errno : 0;
  free(path);
  return (Term)(u32)err;
}

// Hvf.size_kib(path) -> U32: the KiB a file holds on the host's disk on its
// own: its allocated blocks (a sparse file counts what it holds) less those
// it shares with a clone (a snapshot's disk copy, cloned copy-on-write,
// shares nearly all of its disk's blocks at first), 0 when none. Where the
// file system cannot say what is shared, all its blocks.
#ifdef __APPLE__
#include <sys/attr.h>
static int hvf_own_bytes(const char* path, u64* out) {
  struct attrlist al;
  memset(&al, 0, sizeof al);
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.forkattr    = ATTR_CMNEXT_PRIVATESIZE;
  struct {
    uint32_t len;
    off_t    priv;
  } __attribute__((packed)) b;
  if (getattrlist(path, &al, &b, sizeof b, FSOPT_ATTR_CMN_EXTENDED | FSOPT_NOFOLLOW) != 0 || b.len < sizeof b) {
    return -1;
  }
  *out = b.priv > 0 ? (u64)b.priv : 0;
  return 0;
}
#else
#include <linux/fiemap.h>
static int hvf_own_bytes(const char* path, u64* out) {
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return -1;
  }
  enum { N = 256 };
  static union {
    struct fiemap m;
    char          b[sizeof(struct fiemap) + N * sizeof(struct fiemap_extent)];
  } u;
  u64 at = 0, own = 0;
  int ok = 0;
  for (;;) {
    memset(&u.m, 0, sizeof u.m);
    u.m.fm_start        = at;
    u.m.fm_length       = ~0ULL - at;
    u.m.fm_flags        = FIEMAP_FLAG_SYNC;
    u.m.fm_extent_count = N;
    if (ioctl(fd, FS_IOC_FIEMAP, &u.m) != 0) {
      break;
    }
    int last = u.m.fm_mapped_extents == 0;
    for (u32 i = 0; i < u.m.fm_mapped_extents; i++) {
      struct fiemap_extent* x = &u.m.fm_extents[i];
      if (!(x->fe_flags & FIEMAP_EXTENT_SHARED)) {
        own += x->fe_length;
      }
      at   = x->fe_logical + x->fe_length;
      last = last || (x->fe_flags & FIEMAP_EXTENT_LAST);
    }
    if (last) {
      ok = 1;
      break;
    }
  }
  close(fd);
  if (!ok) {
    return -1;
  }
  *out = own;
  return 0;
}
#endif
Term hvf_size_kib_run(Env e, Term* f, IoWork* w) {
  u64         n;
  char*       path = io_cstr(e, f[0], &n);
  struct stat st;
  u64         k = 0, own;
  if (lstat(path, &st) == 0) {
    k = (u64)st.st_blocks / 2;
    if (S_ISREG(st.st_mode) && hvf_own_bytes(path, &own) == 0 && own / 1024 < k) {
      k = (own + 1023) / 1024;
    }
  }
  free(path);
  return (Term)(u32)(k > 0xffffffffu ? 0xffffffffu : k);
}

// Hvf.ram_settle() -> U32: maps the guest RAM the host wrote since the last
// call again onto itself (hvf_wrote: the second charge for it goes); the
// KiB successfully remapped, or 0xFFFFFFFF where nothing needs it (Linux: KVM's memory
// is charged once).
#ifdef __APPLE__
// The caller already took the marks for these pages. Restore them on
// failure without overwriting any new marks from concurrent device IO.
static uint64_t hvf_settle_pages(uint64_t first, uint64_t end) {
  uint8_t* p = hvf_ram + (first << HVF_HW_SHIFT);
  uint64_t n = (end - first) << HVF_HW_SHIFT;
  mach_vm_address_t t = (mach_vm_address_t)p;
  vm_prot_t cur, max;
  if (mach_vm_remap(mach_task_self(), &t, n, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), t,
                    FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS) {
    hvf_wrote(p, n);
    return 0;
  }
  return end - first;
}
#endif

Term hvf_ram_settle_run(Env e, Term* f, IoWork* w) {
#ifdef __APPLE__
  if (hvf_hw == NULL) {
    return (Term)HVF_ERR;
  }
  uint64_t pages = hvf_ram_size >> HVF_HW_SHIFT, words = (pages + 63) / 64, done = 0;
  uint64_t first = 0, end = 0;
  pthread_mutex_lock(&hvf_ram_lock);
  for (uint64_t wi = 0; wi < words; wi++) {
    if (!atomic_load_explicit(&hvf_hw[wi], memory_order_relaxed)) continue;
    uint64_t bits = atomic_exchange_explicit(&hvf_hw[wi], 0, memory_order_relaxed);
    uint64_t base = wi * 64;
    if (pages - base < 64) bits &= (1ull << (pages - base)) - 1;
    // Skip gaps and consume a contiguous run at a time. Keep the last
    // run pending so it can extend across any number of full words.
    while (bits) {
      uint64_t start = base + __builtin_ctzll(bits);
      if (start != end) {
        if (end) done += hvf_settle_pages(first, end);
        first = start;
      }
      // Adding the lowest set bit carries through its whole run.
      // Overflow means the run reached the end of the word.
      uint64_t next = bits + (bits & -bits);
      end = base + (next ? __builtin_ctzll(next) : 64);
      bits &= next;
    }
  }
  if (end) done += hvf_settle_pages(first, end);
  pthread_mutex_unlock(&hvf_ram_lock);
  return (Term)(u32)(done << (HVF_HW_SHIFT - 10));
#else
  return (Term)HVF_ERR;
#endif
}

// Hvf.ram_kib(kind) -> U32: guest RAM the host holds, in KiB (mincore over
// the RAM mapping): kind 0 resident, 1 compressed (macOS: paged out to the
// compressor; Linux: 0). status json's "ram" (what the VMM's footprint
// holds for guest RAM, against its own memory).
Term hvf_ram_kib_run(Env e, Term* f, IoWork* w) {
  size_t pg = (size_t)getpagesize(), k = hvf_ram ? (size_t)(hvf_ram_size / pg) : 0;
  char*  v  = k ? malloc(k) : NULL;
  u64    n  = 0;
  if (v && mincore(hvf_ram, (size_t)hvf_ram_size, v) == 0) {
    for (size_t i = 0; i < k; i++) {
#ifdef __APPLE__
      int paged = (v[i] & MINCORE_PAGED_OUT) != 0;
#else
      int paged = 0;
#endif
      n += (u32)f[0] == 0 ? (v[i] & 1) != 0 : paged;
    }
  }
  free(v);
  n = n * (pg / 1024);
  return (Term)(u32)(n > 0xffffffffu ? 0xffffffffu : n);
}

// Hvf.disk_discard(disk, off_hi, off_lo, len_hi, len_lo) -> U32: frees the
// image's blocks in [off, off+len): a hole that reads as zeros (virtio-blk
// DISCARD: src/virtio/blk.bend picks whole 4 KiB blocks). 0, or an errno;
// a file system that cannot punch holes keeps the blocks (discard is
// advisory: the request still succeeds).
#ifndef __APPLE__
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif
int fallocate(int fd, int mode, off_t offset, off_t len);
#endif

// A hole in a file (it reads as zeros), or -1.
static int hvf_punch(int fd, off_t off, off_t len) {
#ifdef __APPLE__
  struct fpunchhole p = {0, 0, off, len};
  return fcntl(fd, F_PUNCHHOLE, &p) == 0 ? 0 : -1;
#else
  return fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len) == 0 ? 0 : -1;
#endif
}

// Hvf.snap_rebase(path, off_hi, off_lo, private) -> U32: guest RAM maps the snapshot
// just written at path (RAM at the offset), copy-on-write, in place of what
// it mapped: the pages it holds become the file's (clean: the host may
// drop them and read them back), and the next snapshot starts as its clone
// and writes only what changed since (hvf_put_ram). Only with the VM
// paused and the machine held (src: snapshot in host/main.bend): no vCPU
// runs and no effect touches RAM meanwhile. 0, or an errno (RAM as it was).
// private (a hibernate file, which Bend removes at once): opened for
// writing too, for Hvf.hib_update.
Term hvf_snap_rebase_run(Env e, Term* f, IoWork* w) {
  u64         n;
  char*       path = io_cstr(e, f[0], &n);
  uint64_t    off  = hvf_u64(f[1], f[2]);
  int         priv = (u32)f[3] != 0;
  struct stat st;
  int         fd = open(path, (priv ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC);
  free(path);
  if (fd < 0) {
    return (Term)(u32)errno;
  }
  if (!hvf_ram || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size < off + hvf_ram_size ||
      off % (uint64_t)getpagesize() != 0) {
    close(fd);
    return (Term)(u32)EINVAL;
  }
  // the file maps (checked away from RAM first, so a refusal leaves RAM as
  // it was)
  void* t = mmap(NULL, hvf_ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, (off_t)off);
  if (t == MAP_FAILED) {
    int err = errno;
    close(fd);
    return (Term)(u32)err;
  }
  munmap(t, hvf_ram_size);
#ifdef __APPLE__
  pthread_mutex_lock(&hvf_ram_lock);
  if (vmb_unmap(hvf_ram_base, hvf_ram_size) != 0) {
    pthread_mutex_unlock(&hvf_ram_lock);
    close(fd);
    return (Term)(u32)EBUSY;
  }
#endif
  // (KVM follows the host mapping: no memory slot changes)
  if (mmap(hvf_ram, hvf_ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, (off_t)off) == MAP_FAILED) {
    fprintf(stderr, "bend-vmm: guest RAM lost while mapping the snapshot (%s)\n", strerror(errno));
    abort();
  }
#ifdef __APPLE__
  if (vmb_map(hvf_ram, hvf_ram_base, hvf_ram_size, VMB_R | VMB_W | VMB_X) != 0) {
    fprintf(stderr, "bend-vmm: cannot map guest RAM back after a snapshot\n");
    abort();
  }
  pthread_mutex_unlock(&hvf_ram_lock);
#endif
  if (hvf_base_fd >= 0) {
    close(hvf_base_fd);
  }
  hvf_base_fd      = fd;
  hvf_base_off     = off;
  hvf_base_private = priv;
  return (Term)0;
}

// Hvf.hib_mark(op) -> U32: whether the VM is hibernated, as Bend says (op
// 1: a hibernate succeeded; 2: the VM resumed; 0: only asked). The flag.
static int hvf_hibernated;
Term hvf_hib_mark_run(Env e, Term* f, IoWork* w) {
  u32 op = (u32)f[0];
  if (op == 1) {
    hvf_hibernated = 1;
  } else if (op == 2) {
    hvf_hibernated = 0;
  }
  return (Term)(u32)hvf_hibernated;
}

// Hvf.hib_update() -> U32: with guest RAM mapping a hibernate file
// (hvf_base_private), the pages the guest or the host wrote since (Linux:
// /proc/self/pagemap says a page is anonymous, present or swapped: a
// copy-on-write copy) are written into that file in place; then all of RAM
// leaves the mapping (MADV_DONTNEED) and reads back from the file: the cost
// is the pages that changed, on any file system. Only with the VM paused and the
// machine held, as Hvf.snap_rebase. 0, ENOTSUP (macOS: a clone does it),
// ENOENT (no hibernate file), or an errno (RAM as the guest left it: a page
// is dropped only once the file holds it).
Term hvf_hib_update_run(Env e, Term* f, IoWork* w) {
#ifdef __APPLE__
  return (Term)(u32)ENOTSUP;
#else
  if (!hvf_ram || hvf_base_fd < 0 || !hvf_base_private) {
    return (Term)(u32)ENOENT;
  }
  int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (pm < 0) {
    return (Term)(u32)errno;
  }
  uint64_t ps    = (uint64_t)getpagesize();
  uint64_t pages = hvf_ram_size / ps;
  uint64_t first = (uint64_t)(uintptr_t)hvf_ram / ps;
  uint64_t ents[512];
  HvfRamRun run = {0};
  int err = 0;
  for (uint64_t i = 0; i < pages && !err; i += 512) {
    uint64_t k = pages - i < 512 ? pages - i : 512;
    ssize_t got = pread(pm, ents, k * 8, (off_t)((first + i) * 8));
    if (got != (ssize_t)(k * 8)) {
      err = got < 0 ? errno : EIO;
      break;
    }
    for (uint64_t j = 0; j < k; j++) {
      // bit 63 present, 62 swapped, 61 a file page (or shared)
      int changed = (((ents[j] >> 63) & 1) && !((ents[j] >> 61) & 1)) || ((ents[j] >> 62) & 1);
      if (changed && hvf_ram_queue(hvf_base_fd, (off_t)hvf_base_off, &run, (i + j) * ps, ps, 0, 1) != 0) {
        err = errno;
        break;
      }
    }
  }
  if (!err && hvf_ram_flush(hvf_base_fd, (off_t)hvf_base_off, &run) != 0) err = errno;
  close(pm);
  if (!err) {
    // the file holds all of RAM now: every page leaves the mapping, the
    // copies and the file's own pages the guest read too (Linux counts
    // those in the VMM's resident set; the kernel may drop them as cache)
    madvise(hvf_ram, hvf_ram_size, MADV_DONTNEED);
  }
  return (Term)(u32)err;
#endif
}
Term hvf_disk_discard_run(Env e, Term* f, IoWork* w) {
  int   fd  = hvf_disk(f[0]);
  off_t off = (off_t)hvf_u64(f[1], f[2]);
  off_t len = (off_t)hvf_u64(f[3], f[4]);
  if (fd < 0 || len <= 0) {
    return (Term)(u32)(fd < 0 ? EBADF : 0);
  }
#ifdef __APPLE__
  struct fpunchhole p = {0, 0, off, len};
  return (Term)(u32)(fcntl(fd, F_PUNCHHOLE, &p) == 0 ? 0 : errno);
#else
  return (Term)(u32)(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len) == 0 ? 0 : errno);
#endif
}

// qcow2 cluster reuse (src/disk/store.bend, Store.alloc decides): the hint
// Bend keeps per image between requests, the image's size, and a range
// made to read as zeros.
static struct {
  uint64_t hint[HVF_MAX_DISKS];
} hvf_dspace __attribute__((aligned(128)));

// Hvf.disk_space(disk) -> List<U32>: [hint hi, lo, size hi, lo].
Term hvf_disk_space_run(Env e, Term* f, IoWork* w) {
  u32         d  = (u32)f[0];
  int         fd = hvf_disk(f[0]);
  struct stat st;
  uint64_t    h = d < HVF_MAX_DISKS ? hvf_dspace.hint[d] : 0;
  uint64_t    n = fd >= 0 && fstat(fd, &st) == 0 ? (uint64_t)st.st_size : 0;
  uint32_t    ws[4] = {(uint32_t)(h >> 32), (uint32_t)h, (uint32_t)(n >> 32), (uint32_t)n};
  return hvf_words(e, ws, 4);
}

// Hvf.disk_set_hint(disk, hi, lo) -> U32: keeps the hint. 0.
Term hvf_disk_set_hint_run(Env e, Term* f, IoWork* w) {
  u32 d = (u32)f[0];
  if (d < HVF_MAX_DISKS) {
    hvf_dspace.hint[d] = hvf_u64(f[1], f[2]);
  }
  return (Term)0;
}

// Hvf.disk_zero(disk, off_hi, off_lo, len) -> U32: the range reads as zeros
// afterwards: a hole where the file system punches one, else zeros
// written. 0, or 0xFFFFFFFF (marked for Hvf.disk_status).
Term hvf_disk_zero_run(Env e, Term* f, IoWork* w) {
  int   fd  = hvf_disk(f[0]);
  off_t off = (off_t)hvf_u64(f[1], f[2]);
  u64   len = (u32)f[3];
  if (fd < 0) {
    return hvf_disk_mark(f[0], (Term)HVF_ERR);
  }
#ifdef __APPLE__
  struct fpunchhole p = {0, 0, off, (off_t)len};
  if (fcntl(fd, F_PUNCHHOLE, &p) == 0) {
    return (Term)0;
  }
#else
  if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, (off_t)len) == 0) {
    return (Term)0;
  }
#endif
  static const char z[65536];
  for (u64 at = 0; at < len;) {
    size_t  n = len - at < sizeof z ? (size_t)(len - at) : sizeof z;
    ssize_t k = pwrite(fd, z, n, off + (off_t)at);
    if (k < 0 && errno == EINTR) {
      continue;
    }
    if (k <= 0) {
      return hvf_disk_mark(f[0], (Term)HVF_ERR);
    }
    at += (u64)k;
  }
  return (Term)0;
}

// Hvf.disk_zero_keep(disk, off_hi, off_lo, len) -> U32: the range reads as
// zeros afterwards and stays allocated (WRITE_ZEROES without UNMAP): the
// file system's zero range (Linux FALLOC_FL_ZERO_RANGE), else zeros
// written. 0, or 0xFFFFFFFF (marked for Hvf.disk_status).
Term hvf_disk_zero_keep_run(Env e, Term* f, IoWork* w) {
  int   fd  = hvf_disk(f[0]);
  off_t off = (off_t)hvf_u64(f[1], f[2]);
  u64   len = (u32)f[3];
  if (fd < 0) {
    return hvf_disk_mark(f[0], (Term)HVF_ERR);
  }
#ifndef __APPLE__
#ifndef FALLOC_FL_ZERO_RANGE
#define FALLOC_FL_ZERO_RANGE 0x10
#endif
  if (fallocate(fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE, off, (off_t)len) == 0) {
    return (Term)0;
  }
#endif
  static const char z[65536];
  for (u64 at = 0; at < len;) {
    size_t  n = len - at < sizeof z ? (size_t)(len - at) : sizeof z;
    ssize_t k = pwrite(fd, z, n, off + (off_t)at);
    if (k < 0 && errno == EINTR) {
      continue;
    }
    if (k <= 0) {
      return hvf_disk_mark(f[0], (Term)HVF_ERR);
    }
    at += (u64)k;
  }
  return (Term)0;
}

// Hvf.ram_release(iovs) -> U32: lets go of the host memory behind pieces of
// guest RAM (virtio-balloon free page reporting; src/virtio/balloon.bend
// hands whole 16 KiB blocks; release whole host pages in their union). The
// guest does not touch a range while it reports it. On macOS the range is
// unmapped from the guest, replaced by fresh anonymous pages and mapped
// again: its memory leaves the process at once and the guest reads zeros
// there next (where a step fails, MADV_FREE_REUSABLE instead: the pages go
// under memory pressure, zeros or the old contents). On Linux
// MADV_DONTNEED (KVM follows it): zeros for anonymous RAM, the snapshot
// file's contents for RAM mapped from a snapshot. 0, or 0xFFFFFFFF (a
// piece outside RAM).
#ifdef __APPLE__
static void hvf_ram_drop_locked(uint8_t* a, uint64_t n);
static void hvf_ram_drop(uint8_t* a, uint64_t n) {
  pthread_mutex_lock(&hvf_ram_lock);
  hvf_ram_drop_locked(a, n);
  pthread_mutex_unlock(&hvf_ram_lock);
}
static void hvf_ram_drop_locked(uint8_t* a, uint64_t n) {
  uint64_t gpa = hvf_ram_base + (uint64_t)(a - hvf_ram);
  if (vmb_unmap(gpa, n) != 0) {
    if (hvf_trace & 16) {
      fprintf(stderr, "[trace] balloon: unmap of 0x%llx +%llu refused\n", (unsigned long long)gpa, (unsigned long long)n);
    }
    madvise(a, n, MADV_FREE_REUSABLE);
    return;
  }
  if (mmap(a, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED) {
    if (hvf_trace & 16) {
      fprintf(stderr, "[trace] balloon: fresh pages at 0x%llx refused\n", (unsigned long long)gpa);
    }
    madvise(a, n, MADV_FREE_REUSABLE);
  } else {
    hvf_track_pages(a, n, 0);
  }
  if (vmb_map(a, gpa, n, VMB_R | VMB_W | VMB_X) != 0) {
    fprintf(stderr, "bend-vmm: cannot map guest RAM back at 0x%llx after a balloon release\n", (unsigned long long)gpa);
  }
}
#else
static void hvf_ram_drop(uint8_t* a, uint64_t n) {
  madvise(a, n, MADV_DONTNEED);
}
#endif

// A single validated report owns all its ranges until the queue is
// acknowledged. Join them before rounding inward to host pages. Four
// 16 KiB pieces can cover a 64 KiB host page, and adjacent pages need
// just one unmap/remap on macOS. Never carry pieces across reports.
typedef struct {
  uintptr_t start, end;
} HvfFreeRange;

static int hvf_free_order(const void* x, const void* y) {
  uintptr_t a = ((const HvfFreeRange*)x)->start;
  uintptr_t b = ((const HvfFreeRange*)y)->start;
  return (a > b) - (a < b);
}

static void hvf_ram_drop_batch(uint8_t** hva, const u64* len, int n, uintptr_t pg) {
  HvfFreeRange ranges[HVF_MAX_IOVS];
  int sorted = 1;
  for (int i = 0; i < n; i++) {
    uintptr_t a = (uintptr_t)hva[i];
    ranges[i] = (HvfFreeRange){a, a + len[i]};
    if (i && a < ranges[i - 1].start) {
      sorted = 0;
    }
  }
  if (!sorted) {
    qsort(ranges, n, sizeof *ranges, hvf_free_order);
  }
  for (int i = 0; i < n;) {
    uintptr_t a = ranges[i].start, e = ranges[i].end;
    i++;
    while (i < n && ranges[i].start <= e) {
      if (ranges[i].end > e) {
        e = ranges[i].end;
      }
      i++;
    }
    a = (a + pg - 1) & ~(pg - 1);
    e &= ~(pg - 1);
    if (a < e) {
      if (hvf_trace & 16) {
        fprintf(stderr, "[trace] balloon release %p +%llu\n", (void*)a, (unsigned long long)(e - a));
      }
      hvf_ram_drop((uint8_t*)a, (uint64_t)(e - a));
    }
  }
}

Term hvf_ram_release_run(Env e, Term* f, IoWork* w) {
  static uint8_t* hva[HVF_MAX_IOVS];
  static u64      len[HVF_MAX_IOVS];
  u64             nb;
  char*           b = io_cbuf(e, f[0], &nb, CID(Con));
  int             n = hvf_iovs(b, nb, hva, len, HVF_MAX_IOVS);
  free(b);
  if (n > 0) {
    hvf_ram_drop_batch(hva, len, n, (uintptr_t)getpagesize());
  }
  return (Term)(n < 0 ? HVF_ERR : 0);
}

// The console log and share quotas (Hvf.console_log, Hvf.share_quota):
// placed after the hot paths.

// The console log (--console-log): stdout becomes the log file (dup2), so
// console output takes the same path as ever.
static char*  hvf_clog_path;
static mode_t hvf_clog_mode = 0600; // Files.private, from Hvf.console_log

static int hvf_clog_open(int trunc) {
  int fd = open(hvf_clog_path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC | (trunc ? O_TRUNC : 0), hvf_clog_mode);
  if (fd < 0) {
    return errno;
  }
  pthread_mutex_lock(&hvf_out_wmu);
  int r = dup2(fd, 1) < 0 ? errno : 0;
  pthread_mutex_unlock(&hvf_out_wmu);
  close(fd);
  return r;
}

// Hvf.console_log(path, mode) -> U32: console output goes to the file at
// path (appended; never through a symlink; made with mode, Files.private)
// instead of stdout. 0, or an errno.
Term hvf_console_log_run(Env e, Term* f, IoWork* w) {
  u64 n;
  hvf_clog_mode = (mode_t)(u32)f[1];
  free(hvf_clog_path);
  hvf_clog_path = io_cstr(e, f[0], &n);
  return (Term)(u32)hvf_clog_open(0);
}

// Hvf.console_size() -> List<U32>: the bytes the console log holds (hi,
// lo); src/dev/conlog.bend decides when it rotates.
Term hvf_console_size_run(Env e, Term* f, IoWork* w) {
  struct stat st;
  uint64_t    n     = hvf_clog_path && fstat(1, &st) == 0 ? (uint64_t)st.st_size : 0;
  uint32_t    ws[2] = {(uint32_t)(n >> 32), (uint32_t)n};
  return hvf_words(e, ws, 2);
}

// Hvf.console_reopen() -> U32: a new, empty log at the console log's path
// (after Bend's renames: src/dev/conlog.bend, Log.moves). 0, or an errno.
Term hvf_console_reopen_run(Env e, Term* f, IoWork* w) {
  return (Term)(u32)(hvf_clog_path ? hvf_clog_open(1) : 0);
}

// Hvf.share_quota(share, hi, lo) -> U32: the share's quota in bytes (0:
// none); with one, what its files hold now is summed. 0.
Term hvf_share_quota_run(Env e, Term* f, IoWork* w) {
  u32 sh = (u32)f[0];
  if (sh >= (u32)hvf_nshares) {
    return (Term)HVF_ERR;
  }
  hvf_share_quota_b[sh] = hvf_u64(f[1], f[2]);
  hvf_walk_sum          = 0;
  if (hvf_share_quota_b[sh]) {
    nftw(hvf_shares[sh], hvf_walk_one, 32, FTW_PHYS);
  }
  hvf_share_used_b[sh] = hvf_walk_sum;
  return (Term)0;
}

// Hvf.share_usage(share) -> List<U32>: [bytes its files hold, its quota]
// (each hi, lo), then [entries it holds, its inode cap].
Term hvf_share_usage_run(Env e, Term* f, IoWork* w) {
  u32      sh = (u32)f[0];
  uint64_t u  = sh < HVF_MAX_SHARES ? (uint64_t)hvf_share_used_b[sh] : 0;
  uint64_t q  = sh < HVF_MAX_SHARES ? hvf_share_quota_b[sh] : 0;
  int64_t  n  = sh < HVF_MAX_SHARES ? hvf_share_inodes_used[sh] : 0;
  uint32_t c  = sh < HVF_MAX_SHARES ? hvf_share_inodes_cap[sh] : 0;
  uint32_t ws[6] = {(uint32_t)(u >> 32), (uint32_t)u, (uint32_t)(q >> 32), (uint32_t)q,
                    n > 0xFFFFFFFFll ? 0xFFFFFFFFu : (uint32_t)n, c};
  return hvf_words(e, ws, 6);
}

// Hvf.share_inodes(share, cap) -> U32: the share's inode cap (0: none);
// with one, the entries under it now are counted. 0.
Term hvf_share_inodes_run(Env e, Term* f, IoWork* w) {
  u32 sh = (u32)f[0];
  if (sh >= (u32)hvf_nshares) {
    return (Term)HVF_ERR;
  }
  hvf_share_inodes_cap[sh] = (u32)f[1];
  hvf_walk_count           = 0;
  if (hvf_share_inodes_cap[sh]) {
    nftw(hvf_shares[sh], hvf_walk_one, 32, FTW_PHYS);
  }
  hvf_share_inodes_used[sh] = hvf_walk_count;
  return (Term)0;
}

// Hvf.share_inodes_add(share, made, freed) -> U32: moves the count (never
// below 0) when the share has a cap. 0.
Term hvf_share_inodes_add_run(Env e, Term* f, IoWork* w) {
  u32 sh = (u32)f[0];
  if (sh < HVF_MAX_SHARES && hvf_share_inodes_cap[sh]) {
    hvf_share_inodes_used[sh] += (int64_t)(u32)f[1] - (int64_t)(u32)f[2];
    if (hvf_share_inodes_used[sh] < 0) {
      hvf_share_inodes_used[sh] = 0;
    }
  }
  return (Term)0;
}

// Effects the program never calls have no id; register only the used ones.
// The VMM's pure work per exit is microseconds, so extra runtime worker
// threads only add contention: default the runtime to one (BENDRTS wins).
static void __attribute__((constructor)) hvf_use(void) {
  setenv("BENDRTS", "--threads 1", 0);
#ifdef CID(Hvf.init)
  io_eff(CID(Hvf.init), hvf_init_run);
#endif
#ifdef CID(Hvf.load)
  io_eff(CID(Hvf.load), hvf_load_run);
#endif
#ifdef CID(Hvf.write)
  io_eff(CID(Hvf.write), hvf_write_run);
#endif
#ifdef CID(Hvf.read)
  io_eff(CID(Hvf.read), hvf_read_run);
#endif
#ifdef CID(Hvf.vcpu)
  io_eff(CID(Hvf.vcpu), hvf_vcpu_run);
#endif
#ifdef CID(Hvf.vcpu_queue)
  io_eff(CID(Hvf.vcpu_queue), hvf_vcpu_queue_run);
#endif
#ifdef CID(Hvf.signals)
  io_eff(CID(Hvf.signals), hvf_signals_run);
#endif
#ifdef CID(Hvf.accept_retry)
  io_eff(CID(Hvf.accept_retry), hvf_accept_retry_run);
#endif
#ifdef CID(Hvf.sock_facts)
  io_eff(CID(Hvf.sock_facts), hvf_sock_facts_run);
#endif
#ifdef CID(Hvf.sock_remove)
  io_eff(CID(Hvf.sock_remove), hvf_sock_remove_run);
#endif
#ifdef CID(Hvf.fsync)
  io_eff(CID(Hvf.fsync), hvf_fsync_run);
#endif
#ifdef CID(Hvf.chmod)
  io_eff(CID(Hvf.chmod), hvf_chmod_run);
#endif
#ifdef CID(Hvf.path_facts)
  io_eff(CID(Hvf.path_facts), hvf_path_facts_run);
#endif
#ifdef CID(Hvf.set_mtime)
  io_eff(CID(Hvf.set_mtime), hvf_set_mtime_run);
#endif
#ifdef CID(Hvf.mkdir)
  io_eff(CID(Hvf.mkdir), hvf_mkdir_run);
#endif
#ifdef CID(Hvf.dir_facts)
  io_eff(CID(Hvf.dir_facts), hvf_dir_facts_run);
#endif
#ifdef CID(Hvf.snap_plans)
  io_eff(CID(Hvf.snap_plans), hvf_snap_plans_run);
#endif
#ifdef CID(Hvf.net_limits)
  io_eff(CID(Hvf.net_limits), hvf_net_limits_run);
#endif
#ifdef CID(Hvf.tcp_connect)
  io_eff(CID(Hvf.tcp_connect), hvf_tcp_connect_run);
#endif
#ifdef CID(Hvf.tcp_wait)
  io_eff(CID(Hvf.tcp_wait), hvf_tcp_wait_run);
#endif
#ifdef CID(Hvf.tcp_recv)
  io_eff(CID(Hvf.tcp_recv), hvf_tcp_recv_run);
#endif
#ifdef CID(Hvf.tcp_release)
  io_eff(CID(Hvf.tcp_release), hvf_tcp_release_run);
#endif
#ifdef CID(Hvf.net_holds)
  io_eff(CID(Hvf.net_holds), hvf_net_holds_run);
#endif
#ifdef CID(Hvf.tcp_fill)
  io_eff(CID(Hvf.tcp_fill), hvf_tcp_fill_run);
#endif
#ifdef CID(Hvf.stage)
  io_eff(CID(Hvf.stage), hvf_stage_run);
#endif
#ifdef CID(Hvf.stage_drop)
  io_eff(CID(Hvf.stage_drop), hvf_stage_drop_run);
#endif
#ifdef CID(Hvf.tcp_send_staged)
  io_eff(CID(Hvf.tcp_send_staged), hvf_tcp_send_staged_run);
#endif
#ifdef CID(Hvf.net_copy)
  io_eff(CID(Hvf.net_copy), hvf_net_copy_run);
#endif
#ifdef CID(Hvf.tcp_shutdown)
  io_eff(CID(Hvf.tcp_shutdown), hvf_tcp_shutdown_run);
#endif
#ifdef CID(Hvf.tcp_flush)
  io_eff(CID(Hvf.tcp_flush), hvf_tcp_flush_run);
#endif
#ifdef CID(Hvf.console_log)
  io_eff(CID(Hvf.console_log), hvf_console_log_run);
#endif
#ifdef CID(Hvf.console_size)
  io_eff(CID(Hvf.console_size), hvf_console_size_run);
#endif
#ifdef CID(Hvf.console_reopen)
  io_eff(CID(Hvf.console_reopen), hvf_console_reopen_run);
#endif
#ifdef CID(Hvf.meta_load)
  io_eff(CID(Hvf.meta_load), hvf_meta_load_run);
#endif
#ifdef CID(Hvf.meta_resolve)
  io_eff(CID(Hvf.meta_resolve), hvf_meta_resolve_run);
#endif
#ifdef CID(Hvf.meta_list)
  io_eff(CID(Hvf.meta_list), hvf_meta_list_run);
#endif
#ifdef CID(Hvf.share_ro)
  io_eff(CID(Hvf.share_ro), hvf_share_ro_run);
#endif
#ifdef CID(Hvf.share_quota)
  io_eff(CID(Hvf.share_quota), hvf_share_quota_run);
#endif
#ifdef CID(Hvf.share_usage)
  io_eff(CID(Hvf.share_usage), hvf_share_usage_run);
#endif
#ifdef CID(Hvf.share_inodes)
  io_eff(CID(Hvf.share_inodes), hvf_share_inodes_run);
#endif
#ifdef CID(Hvf.share_inodes_add)
  io_eff(CID(Hvf.share_inodes_add), hvf_share_inodes_add_run);
#endif
#ifdef CID(Hvf.udp_ages)
  io_eff(CID(Hvf.udp_ages), hvf_udp_ages_run);
#endif
#ifdef CID(Hvf.udp_close)
  io_eff(CID(Hvf.udp_close), hvf_udp_close_run);
#endif
#ifdef CID(Hvf.tcp_over)
  io_eff(CID(Hvf.tcp_over), hvf_tcp_over_run);
#endif
#ifdef CID(Hvf.tcp_flush_act)
  io_eff(CID(Hvf.tcp_flush_act), hvf_tcp_flush_act_run);
#endif
#ifdef CID(Hvf.nat_send)
  io_eff(CID(Hvf.nat_send), hvf_nat_send_run);
#endif
#ifdef CID(Hvf.tcp_close)
  io_eff(CID(Hvf.tcp_close), hvf_tcp_close_run);
#endif
#ifdef CID(Hvf.tcp_abort)
  io_eff(CID(Hvf.tcp_abort), hvf_tcp_abort_run);
#endif
#ifdef CID(Hvf.udp_send)
  io_eff(CID(Hvf.udp_send), hvf_udp_send_run);
#endif
#ifdef CID(Hvf.udp_flows)
  io_eff(CID(Hvf.udp_flows), hvf_udp_flows_run);
#endif
#ifdef CID(Hvf.fdc_stamps)
  io_eff(CID(Hvf.fdc_stamps), hvf_fdc_stamps_run);
#endif
#ifdef CID(Hvf.fdc_put)
  io_eff(CID(Hvf.fdc_put), hvf_fdc_put_run);
#endif
#ifdef CID(Hvf.set_dns)
  io_eff(CID(Hvf.set_dns), hvf_set_dns_run);
#endif
#ifdef CID(Hvf.dns)
  io_eff(CID(Hvf.dns), hvf_dns_run);
#endif
#ifdef CID(Hvf.udp_recv)
  io_eff(CID(Hvf.udp_recv), hvf_udp_recv_run);
#endif
#ifdef CID(Hvf.share_open)
  io_eff(CID(Hvf.share_open), hvf_share_open_run);
#endif
#ifdef CID(Hvf.fs)
  io_eff(CID(Hvf.fs), hvf_fs_run);
#endif
#ifdef CID(Hvf.pause)
  io_eff(CID(Hvf.pause), hvf_pause_run);
#endif
#ifdef CID(Hvf.resume)
  io_eff(CID(Hvf.resume), hvf_resume_run);
#endif
#ifdef CID(Hvf.exit_counts)
  io_eff(CID(Hvf.exit_counts), hvf_exit_counts_run);
#endif
#ifdef CID(Hvf.pause_state)
  io_eff(CID(Hvf.pause_state), hvf_pause_state_run);
#endif
#ifdef CID(Hvf.snap_save)
  io_eff(CID(Hvf.snap_save), hvf_snap_save_run);
#endif
#ifdef CID(Hvf.snap_commit)
  io_eff(CID(Hvf.snap_commit), hvf_snap_commit_run);
#endif
#ifdef CID(Hvf.snap_rebase)
  io_eff(CID(Hvf.snap_rebase), hvf_snap_rebase_run);
#endif
#ifdef CID(Hvf.hib_update)
  io_eff(CID(Hvf.hib_update), hvf_hib_update_run);
#endif
#ifdef CID(Hvf.hib_mark)
  io_eff(CID(Hvf.hib_mark), hvf_hib_mark_run);
#endif
#ifdef CID(Hvf.rename)
  io_eff(CID(Hvf.rename), hvf_rename_run);
#endif
#ifdef CID(Hvf.snap_drop)
  io_eff(CID(Hvf.snap_drop), hvf_snap_drop_run);
#endif
#ifdef CID(Hvf.snap_peek)
  io_eff(CID(Hvf.snap_peek), hvf_snap_peek_run);
#endif
#ifdef CID(Hvf.snap_load)
  io_eff(CID(Hvf.snap_load), hvf_snap_load_run);
#endif
#ifdef CID(Hvf.snap_open)
  io_eff(CID(Hvf.snap_open), hvf_snap_open_run);
#endif
#ifdef CID(Hvf.snap_info)
  io_eff(CID(Hvf.snap_info), hvf_snap_info_run);
#endif
#ifdef CID(Hvf.snap_args)
  io_eff(CID(Hvf.snap_args), hvf_snap_args_run);
#endif
#ifdef CID(Hvf.snap_machine)
  io_eff(CID(Hvf.snap_machine), hvf_snap_machine_run);
#endif
#ifdef CID(Hvf.snap_gic)
  io_eff(CID(Hvf.snap_gic), hvf_snap_gic_run);
#endif
#ifdef CID(Hvf.ctl_listen)
  io_eff(CID(Hvf.ctl_listen), hvf_ctl_listen_run);
#endif
#ifdef CID(Hvf.ctl_next)
  io_eff(CID(Hvf.ctl_next), hvf_ctl_next_run);
#endif
#ifdef CID(Hvf.ctl_reply)
  io_eff(CID(Hvf.ctl_reply), hvf_ctl_reply_run);
#endif
#ifdef CID(Hvf.vsock_base)
  io_eff(CID(Hvf.vsock_base), hvf_vsock_base_run);
#endif
#ifdef CID(Hvf.unix_connect)
  io_eff(CID(Hvf.unix_connect), hvf_unix_connect_run);
#endif
#ifdef CID(Hvf.vsock_listen)
  io_eff(CID(Hvf.vsock_listen), hvf_vsock_listen_run);
#endif
#ifdef CID(Hvf.vsock_accept)
  io_eff(CID(Hvf.vsock_accept), hvf_vsock_accept_run);
#endif
#ifdef CID(Hvf.err_text)
  io_eff(CID(Hvf.err_text), hvf_err_text_run);
#endif
#ifdef CID(Hvf.fwd_listen)
  io_eff(CID(Hvf.fwd_listen), hvf_fwd_listen_run);
#endif
#ifdef CID(Hvf.fwd_accept)
  io_eff(CID(Hvf.fwd_accept), hvf_fwd_accept_run);
#endif
#ifdef CID(Hvf.fw_load)
  io_eff(CID(Hvf.fw_load), hvf_fw_load_run);
#endif
#ifdef CID(Hvf.pmem)
  io_eff(CID(Hvf.pmem), hvf_pmem_run);
#endif
#ifdef CID(Hvf.flash)
  io_eff(CID(Hvf.flash), hvf_flash_run);
#endif
#ifdef CID(Hvf.fb_init)
  io_eff(CID(Hvf.fb_init), hvf_fb_init_run);
#endif
#ifdef CID(Hvf.fb_dump)
  io_eff(CID(Hvf.fb_dump), hvf_fb_dump_run);
#endif
#if defined(__OBJC__) && defined(CID(Window.frame)) && defined(CID(Hvf.fb_present))
  io_eff(CID(Hvf.fb_present), hvf_fb_present_run);
#endif
#ifdef CID(Hvf.irq)
  io_eff(CID(Hvf.irq), hvf_irq_run);
#endif
#ifdef CID(Hvf.pack_open)
  io_eff(CID(Hvf.pack_open), hvf_pack_open_run);
#endif
#ifdef CID(Hvf.pack_read)
  io_eff(CID(Hvf.pack_read), hvf_pack_read_run);
#endif
#ifdef CID(Hvf.pack_close)
  io_eff(CID(Hvf.pack_close), hvf_pack_close_run);
#endif
#ifdef CID(Hvf.gic_route)
  io_eff(CID(Hvf.gic_route), hvf_gic_route_run);
#endif
#ifdef CID(Hvf.x86_pio_put)
  io_eff(CID(Hvf.x86_pio_put), hvf_x86_pio_put_run);
#endif
#ifdef CID(Hvf.x86_pio_get)
  io_eff(CID(Hvf.x86_pio_get), hvf_x86_pio_get_run);
#endif
#ifdef CID(Hvf.arch)
  io_eff(CID(Hvf.arch), hvf_arch_run);
#endif
#ifdef CID(Hvf.x86_setup)
  io_eff(CID(Hvf.x86_setup), hvf_x86_setup_run);
#endif
#ifdef CID(Hvf.x86_boot)
  io_eff(CID(Hvf.x86_boot), hvf_x86_boot_run);
#endif
#ifdef CID(Hvf.set_args)
  io_eff(CID(Hvf.set_args), hvf_set_args_run);
#endif
#ifdef CID(Hvf.lan_open)
  io_eff(CID(Hvf.lan_open), hvf_lan_open_run);
#endif
#ifdef CID(Hvf.lan_send)
  io_eff(CID(Hvf.lan_send), hvf_lan_send_run);
#endif
#ifdef CID(Hvf.lan_names)
  io_eff(CID(Hvf.lan_names), hvf_lan_names_run);
#endif
#ifdef CID(Hvf.lan_recv)
  io_eff(CID(Hvf.lan_recv), hvf_lan_recv_run);
#endif
#ifdef CID(Hvf.lan_to_ram)
  io_eff(CID(Hvf.lan_to_ram), hvf_lan_to_ram_run);
#endif
#ifdef CID(Hvf.lan_release)
  io_eff(CID(Hvf.lan_release), hvf_lan_release_run);
#endif
#ifdef CID(Hvf.set_prog)
  io_eff(CID(Hvf.set_prog), hvf_set_prog_run);
#endif
#ifdef CID(Hvf.prog)
  io_eff(CID(Hvf.prog), hvf_prog_run);
#endif
#ifdef CID(Hvf.reexec)
  io_eff(CID(Hvf.reexec), hvf_reexec_run);
#endif
#ifdef CID(Hvf.ram_release)
  io_eff(CID(Hvf.ram_release), hvf_ram_release_run);
#endif
#ifdef CID(Hvf.disk_space)
  io_eff(CID(Hvf.disk_space), hvf_disk_space_run);
#endif
#ifdef CID(Hvf.disk_set_hint)
  io_eff(CID(Hvf.disk_set_hint), hvf_disk_set_hint_run);
#endif
#ifdef CID(Hvf.disk_zero)
  io_eff(CID(Hvf.disk_zero), hvf_disk_zero_run);
#endif
#ifdef CID(Hvf.disk_zero_keep)
  io_eff(CID(Hvf.disk_zero_keep), hvf_disk_zero_keep_run);
#endif
#ifdef CID(Hvf.disk_discard)
  io_eff(CID(Hvf.disk_discard), hvf_disk_discard_run);
#endif
#ifdef CID(Hvf.ctl_call)
  io_eff(CID(Hvf.ctl_call), hvf_ctl_call_run);
#endif
#ifdef CID(Hvf.ls)
  io_eff(CID(Hvf.ls), hvf_ls_run);
#endif
#ifdef CID(Hvf.rmdir)
  io_eff(CID(Hvf.rmdir), hvf_rmdir_run);
#endif
#ifdef CID(Hvf.ram_settle)
  io_eff(CID(Hvf.ram_settle), hvf_ram_settle_run);
#endif
#ifdef CID(Hvf.ram_kib)
  io_eff(CID(Hvf.ram_kib), hvf_ram_kib_run);
#endif
#ifdef CID(Hvf.size_kib)
  io_eff(CID(Hvf.size_kib), hvf_size_kib_run);
#endif
#ifdef CID(Hvf.args)
  io_eff(CID(Hvf.args), hvf_args_run);
#endif
#ifdef CID(Hvf.clone)
  io_eff(CID(Hvf.clone), hvf_clone_run);
#endif
#ifdef CID(Hvf.remove)
  io_eff(CID(Hvf.remove), hvf_remove_run);
#endif
#ifdef CID(Hvf.out_limits)
  io_eff(CID(Hvf.out_limits), hvf_out_limits_run);
#endif
#ifdef CID(Hvf.tty_mode)
  io_eff(CID(Hvf.tty_mode), hvf_tty_mode_run);
#endif
#ifdef CID(Hvf.sock_path_max)
  io_eff(CID(Hvf.sock_path_max), hvf_sock_path_max_run);
#endif
#ifdef CID(Hvf.exe_path)
  io_eff(CID(Hvf.exe_path), hvf_exe_path_run);
#endif
#ifdef CID(Hvf.set_exec)
  io_eff(CID(Hvf.set_exec), hvf_set_exec_run);
#endif
#ifdef CID(Hvf.file_size)
  io_eff(CID(Hvf.file_size), hvf_file_size_run);
#endif
#ifdef CID(Hvf.out)
  io_eff(CID(Hvf.out), hvf_out_run);
#endif
#ifdef CID(Hvf.out_flush)
  io_eff(CID(Hvf.out_flush), hvf_out_flush_run);
#endif
#ifdef CID(Hvf.stdin_tty)
  io_eff(CID(Hvf.stdin_tty), hvf_stdin_tty_run);
#endif
#ifdef CID(Hvf.stdin_wait)
  io_eff(CID(Hvf.stdin_wait), hvf_stdin_wait_run);
#endif
#ifdef CID(Hvf.random)
  io_eff(CID(Hvf.random), hvf_random_run);
#endif
#ifdef CID(Hvf.disk_open_with)
  io_eff(CID(Hvf.disk_open_with), hvf_disk_open_with_run);
#endif
#ifdef CID(Hvf.signal_wait)
  io_eff(CID(Hvf.signal_wait), hvf_signal_wait_run);
#endif
#ifdef CID(Hvf.vsock_file)
  io_eff(CID(Hvf.vsock_file), hvf_vsock_file_run);
#endif
#ifdef CID(Hvf.tcp_close_facts)
  io_eff(CID(Hvf.tcp_close_facts), hvf_tcp_close_facts_run);
#endif
#ifdef CID(Hvf.nofile)
  io_eff(CID(Hvf.nofile), hvf_nofile_run);
#endif
#ifdef CID(Hvf.set_nofile)
  io_eff(CID(Hvf.set_nofile), hvf_set_nofile_run);
#endif
#ifdef CID(Hvf.fd_room)
  io_eff(CID(Hvf.fd_room), hvf_fd_room_run);
#endif
#ifdef CID(Hvf.log_state)
  io_eff(CID(Hvf.log_state), hvf_log_state_run);
#endif
#ifdef CID(Hvf.log_put)
  io_eff(CID(Hvf.log_put), hvf_log_put_run);
#endif
#ifdef CID(Hvf.log_once)
  io_eff(CID(Hvf.log_once), hvf_log_once_run);
#endif
#ifdef CID(Hvf.disk_status)
  io_eff(CID(Hvf.disk_status), hvf_disk_status_run);
#endif
#ifdef CID(Hvf.disk_err)
  io_eff(CID(Hvf.disk_err), hvf_disk_err_run);
#endif
#ifdef CID(Hvf.disk_size)
  io_eff(CID(Hvf.disk_size), hvf_disk_size_run);
#endif
#ifdef CID(Hvf.disk_flush)
  io_eff(CID(Hvf.disk_flush), hvf_disk_flush_run);
#endif
#ifdef CID(Hvf.now)
  io_eff(CID(Hvf.now), hvf_now_run);
#endif
#ifdef CID(Hvf.disk_read)
  io_eff(CID(Hvf.disk_read), hvf_disk_read_run);
#endif
#ifdef CID(Hvf.disk_write)
  io_eff(CID(Hvf.disk_write), hvf_disk_write_run);
#endif
#ifdef CID(Hvf.disk_copy)
  io_eff(CID(Hvf.disk_copy), hvf_disk_copy_run);
#endif
#ifdef CID(Hvf.disk_short)
  io_eff(CID(Hvf.disk_short), hvf_disk_short_run);
#endif
#ifdef CID(Hvf.disk_mark)
  io_eff(CID(Hvf.disk_mark), hvf_disk_mark_run);
#endif
#ifdef CID(Hvf.zero_ram)
  io_eff(CID(Hvf.zero_ram), hvf_zero_ram_run);
#endif
#ifdef CID(Hvf.disk_alloc)
  io_eff(CID(Hvf.disk_alloc), hvf_disk_alloc_run);
#endif
#ifdef CID(Hvf.disk_xcopy)
  io_eff(CID(Hvf.disk_xcopy), hvf_disk_xcopy_run);
#endif
#ifdef CID(Hvf.inflate_ram)
  io_eff(CID(Hvf.inflate_ram), hvf_inflate_ram_run);
#endif
#ifdef CID(Hvf.inflate_disk)
  io_eff(CID(Hvf.inflate_disk), hvf_inflate_disk_run);
#endif
}

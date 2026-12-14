#!/usr/bin/env python3
"""Exercise the actual vCPU handoff with a simulated guest and no hypervisor."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "host/hvf.c").read_text()


def section(first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


prelude = r"""
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HVF_MAX_CPUS 1
#define HVF_ERR 42
typedef uint32_t u32;
typedef uint64_t u64, Term;
typedef int Env;
typedef struct { intptr_t hand; } IoWork;
"""
# Leave the OS-specific guest registers out of the stub.
types = section("enum { OP_CREATE,", "#ifdef __APPLE__\n  ") + """
} HvfCpu;
static HvfCpu hvf_cpus[1];
"""
helpers = r"""
static _Atomic int saves, gate_hook, parked_guest;
static _Thread_local int main_clock;
static uint64_t now;
static int spins;

static uint64_t hvf_ns(void) {
  if (main_clock) return now;
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void hvf_relax(void) {
  if (main_clock) { spins++; now += 1000; }
}
static void hvf_apply(HvfCpu* c, HvfQueued* q) { (void)c; (void)q; }
static void hvf_save_regs(HvfCpu* c) {
  assert(pthread_equal(c->thread, pthread_self()));
  saves++;
}
static void hvf_restore_icc(HvfCpu* c) { (void)c; }
static void snapshot(void) {
"""
notify = section("  int live = 0;\n  pthread_mutex_lock(&hvf_gate_mu);", "  vmb_gic_save(")
service = section("static void hvf_service(", "\n}\n") + "\n}\n"
# Force a snapshot to start right after a pause has checked for work.
hook = r"""
static void service_hook(HvfCpu* c) {
  hvf_service(c);
  if (atomic_exchange(&gate_hook, 0)) {
    pthread_mutex_lock(&hvf_gate_mu);
    hvf_save_gen++;
    hvf_saving = 1;
    pthread_cond_broadcast(&hvf_gate_cv);
    pthread_mutex_unlock(&hvf_gate_mu);
  }
}
#define hvf_service service_hook
"""
gate = section("static void hvf_gate(", "#ifdef __APPLE__") + "  (void)total;\n}\n"
gate += section("static void hvf_ungate(", "\n}\n") + "\n}\n"
fake = r"""
static void hvf_do(HvfCpu* c, int cpu) {
  assert(cpu == 0);
  if (c->op == OP_RUN) {
    hvf_gate(c);
    while (parked_guest) usleep(100);
    hvf_ungate();
  }
  c->out[0] = 123;
  c->nout = 1;
}
static Term hvf_words(Env e, u32* data, u64 n) {
  (void)e;
  assert(n == 1);
  return data[0];
}
static Term io_wait_on(IoWork* w, int fd, int events, int timeout, Term (*cb)(Env, IoWork*)) {
  (void)w; (void)fd; (void)events; (void)timeout; (void)cb;
  return 0;
}
static u64 hvf_u64(Term a, Term b) { return a << 32 | b; }
"""
worker = section("static void* hvf_thread(", "// Effects")
assert "pthread_cond_timedwait" not in worker
request = section("static Term hvf_vcpu_more(", "// Hvf.vcpu_queue(")
test = r"""
static IoWork job;
static Term post(int op) {
  Term args[] = {0, op, 0, 0, 0, 0};
  spins = 0;
  return hvf_vcpu_run(0, args, &job);
}
static void finish(Term result) {
  struct pollfd p = {hvf_cpus[0].pipe[0], POLLIN, 0};
  while (!result) {
    assert(poll(&p, 1, 1000) == 1);
    result = hvf_vcpu_more(0, &job);
  }
  assert(result == 123);
}
int main(void) {
  alarm(4);
  main_clock = 1;
  HvfCpu* c = hvf_cpus;
  c->created = 1;
  // Notification present before the worker starts to wait.
  c->save_pending = 1;
  hvf_save_gen = hvf_saving = 1;
  finish(post(OP_CREATE));
  while (saves != 1 || !c->sleeping) usleep(100);
  // Acquiring mu after sleeping is set synchronizes with cond_wait.
  pthread_mutex_lock(&c->mu);
  pthread_mutex_unlock(&c->mu);
  snapshot();
  assert(saves == 2);
  // Long reply, unrelated register request, another run, then fast run.
  parked_guest = 1;
  Term t = post(OP_RUN);
  assert(!t && spins == 40);
  now += 1000000;
  // Exiting must publish completion even while the status side
  // holds the gate lock. Entry still needs that lock.
  while (atomic_load(&hvf_running) != 1) usleep(100);
  pthread_mutex_lock(&hvf_gate_mu);
  parked_guest = 0;
  while (atomic_load(&hvf_running) != 0) usleep(100);
  pthread_mutex_unlock(&hvf_gate_mu);
  finish(t);
  finish(post(OP_GET_REG));
  assert(c->slow_run);
  parked_guest = 1;
  t = post(OP_RUN);
  assert(!t && spins == 0);
  parked_guest = 0;
  finish(t);
  assert(!c->slow_run);
  // A paused worker must handle a missed broadcast as well as a fresh one.
  pthread_mutex_lock(&hvf_gate_mu);
  hvf_paused = 1;
  gate_hook = 1;
  pthread_mutex_unlock(&hvf_gate_mu);
  t = post(OP_RUN);
  assert(!t && spins == 40);
  while (saves != 3) usleep(100);
  pthread_mutex_lock(&hvf_gate_mu);
  while (hvf_saving) pthread_cond_wait(&hvf_gate_cv, &hvf_gate_mu);
  pthread_mutex_unlock(&hvf_gate_mu);
  snapshot();
  assert(saves == 4);
  pthread_mutex_lock(&hvf_gate_mu);
  hvf_paused = 0;
  pthread_cond_broadcast(&hvf_gate_cv);
  pthread_mutex_unlock(&hvf_gate_mu);
  finish(t);
  snapshot();
  assert(saves == 5 && hvf_running == 0);
  puts("PASS idle wait, snapshot delivery and adaptive spin");
}
"""
spin = section("#define HVF_SPIN_NS", "\n")
locks = section("static pthread_mutex_t hvf_gate_mu", "// What a snapshot keeps")
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "handoff.c"
    path.write_text(prelude + types + locks + helpers + notify + "}\n" + service +
                    hook + gate + fake + spin + "\n" + worker + request + test)
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                    "-Werror", "-Wno-unused-variable", "-pthread", "handoff.c", "-o",
                    "handoff"], cwd=tmp, check=True)
    subprocess.run(["./handoff"], cwd=tmp, check=True, timeout=6)

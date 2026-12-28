import Base
import ../src/lib/u64.bend as U
import ../src/lib/bytes.bend as B
import ../src/vmm/abi.bend as V
import ../src/vmm/layout.bend as L
import ../src/vmm/machine.bend as M
import ../src/vmm/snapshot.bend as Snap
import ../src/vmm/snapfile.bend as Sf
import ../src/vmm/control.bend as Ctl
import ../src/dev/pointer.bend as Ptr
import ../src/vmm/cli.bend as Cli
import ../src/vmm/clients.bend as Ck
import ../src/dev/conlog.bend as Cl
import ../src/vmm/opts.bend as Op
import ../src/disk/access.bend as Acc
import ../src/vmm/hostfiles.bend as Hf
import ../src/fs/readonly.bend as Ro
import ../src/fs/meta.bend as Mt
import ../src/vmm/disksnap.bend as Ds
import ../src/virtio/balloon.bend as Bl
import ../src/virtio/balauto.bend as Au
import ../src/vmm/snapdir.bend as Sd
import ../src/vmm/cmds.bend as Cm
import ./api.bend as Api
import ../src/net/limits.bend as Lim
import ../src/net/flush.bend as Fl
import ../src/net/udpflow.bend as Uf
import ../src/net/nat.bend as Nt
import ../src/arm64/psci.bend as Ps
import ../src/arm64/irqroute.bend as Rt
import ../src/disk/pack.bend as Pk
import ../src/virtio/device.bend as D
import ../src/virtio/input.bend as In
import ../src/dev/keymap.bend as Km
import ../src/dev/pflash.bend as Pf
import ../src/dev/escape.bend as Es
import ../src/net/addr.bend as Ad
import ../src/boot/image.bend as I
import ../src/boot/dtb.bend as T
import ./hvf.bend as H
import ./fs.bend as Fs
import ./version.bend as Ver
import ../src/disk/store.bend as St
import ../src/disk/qcow2.bend as Qc
import ../src/x86/layout.bend as X
import ../src/x86/boot.bend as Xb
import ../src/x86/acpi.bend as Xa
import ../src/x86/pio.bend as Xp
import ../src/x86/xexit.bend as Xx

# bend-vmm: boots an arm64 Linux kernel, UEFI firmware or a bare-metal
# payload, or restores a snapshot, on Hypervisor.framework (macOS) or KVM
# (Linux). All machine logic is the pure src/vmm/machine.bend (and the
# snapshot file's layout src/vmm/snapfile.bend, the control protocol
# src/vmm/control.bend, the window's input src/dev/pointer.bend); this file
# only drives it:
#   - one vCPU loop per CPU, each its own Bend computation (IO.spawn), whose
#     H.Host.run parks while the guest runs, so vCPUs run in parallel;
#   - the machine state lives in a one-slot channel, taken by the vCPU whose
#     exit is being handled and put back after, so exits serialize;
#   - interp runs the Vm program an exit handler answers, effect by effect.
#
# usage: see usage() below (bend-vmm --help).

# A VMM message on stderr, after the guest's console output so far.
def log_err(msg: String) -> IO(Unit):
  do IO<Unit>:
    _ : U32 <- H.Hvf.out_flush()
    IO.print_err(msg)

# A VMM message, unless the gate (Hvf.log_gate) dropped it; with a count of
# the ones dropped before it.
def log_gated(drop: Bool, +g: U32, msg: String) -> IO(Unit):
  match drop:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      log_err(Bool.pick(String, U32.is_eq(g, 1), "", "[vmm] (" ++ U32.show((g - 1 : U32)) ++ " messages dropped)\n") ++ "[vmm] " ++ msg)

# A VMM message from the machine: silent when it repeats a once-a-run
# message (Hvf.log_new), else through the gate.
def log_vm(repeat: Bool, msg: String) -> IO(Unit):
  match repeat:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      do IO<Unit>:
        +g : U32 <- H.Hvf.log_gate()
        log_gated(U32.is_zero(g), g, msg)

# "WxH" or "WxH,headless" as a display (src/vmm/cli.bend).
def display_of(spec: String) -> Maybe<&2, T.Display>:
  Cli.Cli.display(spec)

# The display to open a window for: none when headless ("WxH,headless": the
# framebuffer and screendump only, no window to take the host's pointer).
def display_window(+spec: String) -> Maybe<&2, T.Display>:
  Bool.pick(Maybe<&2, T.Display>, String.ends_with(spec, ",headless"), None{}, display_of(spec))

def ram() -> U.U64:
  L.Layout.ram_base()

# RAM size in bytes for mem MiB.
def ram_bytes(mem: U32) -> U.U64:
  U.U64.shl(20n, U.U64.from_u32(mem))

def err() -> U32:
  4294967295

def die_if(bad: Bool, what: String) -> IO(Unit):
  match bad:
    case False{}:
      IO.pure(Unit, Unit{})
    case True{}:
      IO.die(Unit, 1, "bend-vmm: " ++ what)

# Boot registers: PC at entry, X0 the DTB, EL1h with DAIF masked (0x3c5).
def boot_regs(+cpu: U32, entry: U.U64, x0: U.U64) -> IO(Unit):
  do IO<Unit>:
    _ : U32 <- H.Host.set_reg(cpu, V.Reg.pc(), entry)
    _ : U32 <- H.Host.set_reg(cpu, 0, x0)
    _ : U32 <- H.Host.set_reg(cpu, H.Reg.cpsr(), U.U64{0, 965})
    return Unit{}

def advance_pc(cpu: U32) -> IO(U32):
  H.Host.advance_pc(cpu)

# The machine lives in a one-slot channel: take it, handle an exit, put it back.
def take.got(got: Maybe<&1, M.Machine>) -> IO(M.Machine):
  match got:
    case None{}:
      IO.die(M.Machine, 1, "bend-vmm: machine channel closed")
    case Some{m}:
      IO.pure(M.Machine, m)

def take(mc: Chan(M.Machine)) -> IO(M.Machine):
  do IO<M.Machine>:
    got : Maybe<&1, M.Machine> <- Chan.recv(M.Machine, mc)
    take.got(got)

def put(mc: Chan(M.Machine), m: M.Machine) -> IO(Unit):
  do IO<Unit>:
    _ : Result<&1, &1, M.Machine, Unit> <- Chan.send(M.Machine, mc, m)
    return Unit{}

# A UEFI flash command on bank 1 (host/hvf.c, Hvf.flash).
def flash_cmd(cmd: V.FlashCmd) -> IO(U32):
  match cmd:
    case V.FlashRead{off, size}:
      H.Hvf.flash(0, off, size, [])
    case V.FlashWrite{off, bs}:
      H.Hvf.flash(1, off, 0, bs)
    case V.FlashErase{off, len}:
      H.Hvf.flash(2, off, len, [])
    case V.FlashMap{on}:
      H.Hvf.flash(3, Bool.to_u32(on), 0, [])

# A vsock connection's key in the host's socket table (apart from the NAT's).
def vkey(+conn: U32) -> U32:
  (conn .^. 1073741824 : U32)

# A frame onto the LAN: to the VM of MAC dst, or ([]) to every other VM
# there (src/vmm/hostfiles.bend names their sockets).
@unsafe def lan_send.each(names: List<String>, +ws: +List<U32>) -> IO(Unit):
  match names:
    case Nil{}:
      IO.pure(Unit, Unit{})
    case Con{n, rest}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.lan_send(n, ws)
        lan_send.each(rest, ws)

@unsafe def lan_send(all: Bool, +dst: +List<U32>, +ws: +List<U32>) -> IO(Unit):
  match all:
    case False{}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.lan_send(Hf.Files.lan_sock(dst), ws)
        return Unit{}
    case True{}:
      do IO<Unit>:
        names : List<String> <- H.Hvf.lan_names()
        lan_send.each(Hf.Files.lan_peers(names), ws)

# Routes an SPI before it is raised, when src/arm64/irqroute.bend says to
# (an SPI raised from a vCPU's exit goes to that vCPU).
def irq_route(m: Maybe<&2, U32>, +intid: U32) -> IO(U32):
  match m:
    case None{}:
      IO.pure(U32, 0)
    case Some{c}:
      +v = Rt.Route.irouter(c)
      H.Hvf.gic_route(Rt.Route.reg(intid), U.U64.hi(v), U.U64.lo(v))

# Runs the Vm program of an exit of vCPU cpu (Rt.Route.none(): of the
# host's own events, outside any vCPU exit). VmCpuOn starts that vCPU's loop,
# which is defined below (hence @unsafe: the two recurse into each other).
@unsafe def interp(+cpu: U32, +mc: Chan(M.Machine), +done: Chan(U32), -A: Type, m: V.Vm<A>) -> IO(A):
  match m:
    case V.VmRet{x}:
      IO.pure(A, x)
    case V.VmRead{a, n, k}:
      do IO<A>:
        bs : +List<U32> <- H.Host.read(a, n)
        interp(cpu, mc, done, A, k(bs))
    case V.VmWrite{a, bs, next}:
      do IO<A>:
        _ : U32 <- H.Host.write(a, bs)
        interp(cpu, mc, done, A, next)
    case V.VmSetReg{r, v, next}:
      do IO<A>:
        _ : U32 <- H.Host.set_reg(cpu, r, v)
        interp(cpu, mc, done, A, next)
    case V.VmAdvancePc{next}:
      do IO<A>:
        _ : U32 <- advance_pc(cpu)
        interp(cpu, mc, done, A, next)
    case V.VmConsole{bs, next}:
      do IO<A>:
        _ : U32 <- H.Hvf.out(bs)
        interp(cpu, mc, done, A, next)
    case V.VmIrq{+i, +l, next}:
      do IO<A>:
        _ : U32 <- irq_route(Rt.Route.target(cpu, i, l), i)
        _ : U32 <- H.Hvf.irq(i, Bool.to_u32(l))
        interp(cpu, mc, done, A, next)
    case V.VmPower{op, next}:
      interp(cpu, mc, done, A, next)
    case V.VmCpuOn{+c, e, x, next}:
      do IO<A>:
        _ : U32 <- H.Host.vcpu_create(c)
        boot_regs(c, e, x)
        IO.spawn(Unit, vcpu_loop(c, mc, done))
        interp(cpu, mc, done, A, next)
    case V.VmLog{+msg, next}:
      do IO<A>:
        new : U32 <- H.Hvf.log_new(msg)
        log_vm(U32.is_zero(new), msg)
        interp(cpu, mc, done, A, next)
    case V.VmDiskRead{d, off, n, k}:
      do IO<A>:
        bs : +List<U32> <- H.Host.disk_read(d, off, n)
        interp(cpu, mc, done, A, k(bs))
    case V.VmDiskWrite{d, off, bs, next}:
      do IO<A>:
        _ : U32 <- H.Host.disk_write(d, off, bs)
        interp(cpu, mc, done, A, next)
    case V.VmPackOpen{slot, key, path, k}:
      do IO<A>:
        ws : +List<U32> <- H.Hvf.pack_open(slot, key, path, Acc.Access.pack_flags())
        interp(cpu, mc, done, A, k(ws))
    case V.VmPackRead{slot, key, +off, iovs, k}:
      do IO<A>:
        got : U32 <- H.Hvf.pack_read(slot, key, U.U64.hi(off), U.U64.lo(off), H.Host.iovs(iovs))
        interp(cpu, mc, done, A, k(got))
    case V.VmPackClose{slot, key, next}:
      do IO<A>:
        _ : U32 <- H.Hvf.pack_close(slot, key)
        interp(cpu, mc, done, A, next)
    case V.VmDiskToRam{d, off, iovs, next}:
      do IO<A>:
        _ : U32 <- H.Host.disk_copy(d, 0, off, iovs)
        interp(cpu, mc, done, A, next)
    case V.VmRamToDisk{d, off, iovs, next}:
      do IO<A>:
        _ : U32 <- H.Host.disk_copy(d, 1, off, iovs)
        interp(cpu, mc, done, A, next)
    case V.VmStage{iovs, k}:
      do IO<A>:
        slot : U32 <- H.Host.stage(iovs)
        interp(cpu, mc, done, A, k(slot))
    case V.VmZeroRam{iovs, next}:
      do IO<A>:
        _ : U32 <- H.Hvf.zero_ram(H.Host.iovs(iovs))
        interp(cpu, mc, done, A, next)
    case V.VmRamRelease{iovs, next}:
      do IO<A>:
        _ : U32 <- H.Hvf.ram_release(H.Host.iovs(iovs))
        interp(cpu, mc, done, A, next)
    case V.VmLanToRam{iovs, next}:
      do IO<A>:
        _ : U32 <- H.Hvf.lan_to_ram(H.Host.iovs(iovs))
        interp(cpu, mc, done, A, next)
    case V.VmDiskAlloc{d, len, k}:
      do IO<A>:
        at : U.U64 <- H.Host.disk_alloc(d, len)
        interp(cpu, mc, done, A, k(at))
    case V.VmDiskCopy{sd, so, dd, doff, len, next}:
      do IO<A>:
        _ : U32 <- H.Host.disk_xcopy(sd, so, dd, doff, len)
        interp(cpu, mc, done, A, next)
    case V.VmInflateToRam{d, off, clen, skip, iovs, next}:
      do IO<A>:
        _ : U32 <- H.Host.inflate_ram(d, off, clen, skip, iovs)
        interp(cpu, mc, done, A, next)
    case V.VmInflateToDisk{d, off, clen, dd, doff, skip, len, next}:
      do IO<A>:
        _ : U32 <- H.Host.inflate_disk(d, off, clen, dd, doff, skip, len)
        interp(cpu, mc, done, A, next)
    case V.VmDiskStatus{d, k}:
      do IO<A>:
        rc : U32 <- H.Hvf.disk_status(d)
        interp(cpu, mc, done, A, k(rc))
    case V.VmNetToRam{conn, off, iovs, next}:
      do IO<A>:
        _ : U32 <- H.Host.net_copy(conn, off, iovs)
        interp(cpu, mc, done, A, next)
    case V.VmVsToRam{+conn, off, iovs, next}:
      do IO<A>:
        _ : U32 <- H.Host.net_copy(vkey(conn), off, iovs)
        interp(cpu, mc, done, A, next)
    case V.VmRandom{n, k}:
      do IO<A>:
        bs : +List<U32> <- H.Hvf.random(n)
        interp(cpu, mc, done, A, k(bs))
    case V.VmNow{k}:
      do IO<A>:
        t : U.U64 <- H.Host.now()
        interp(cpu, mc, done, A, k(t))
    case V.VmDiskFlush{d, next}:
      do IO<A>:
        _ : U32 <- H.Hvf.disk_flush(d)
        interp(cpu, mc, done, A, next)
    case V.VmDiskDiscard{d, off, len, next}:
      do IO<A>:
        _ : U32 <- H.Host.disk_discard(d, off, len)
        interp(cpu, mc, done, A, next)
    case V.VmDiskSpace{d, op, at, len, k}:
      do IO<A>:
        ws : +List<U32> <- H.Host.disk_space(d, op, at, len)
        interp(cpu, mc, done, A, k(ws))
    case V.VmNet{cmd, next}:
      do IO<A>:
        net_cmd(mc, done, cmd)
        interp(cpu, mc, done, A, next)
    case V.VmVsock{cmd, next}:
      do IO<A>:
        vsock_cmd(mc, done, cmd)
        interp(cpu, mc, done, A, next)
    case V.VmFlash{cmd, k}:
      do IO<A>:
        v : U32 <- flash_cmd(cmd)
        interp(cpu, mc, done, A, k(v))
    case V.VmFs{sh, op, k}:
      do IO<A>:
        r : V.FsResult <- Fs.Host.fs(sh, op)
        interp(cpu, mc, done, A, k(r))

# Host network: the NAT's commands run on host sockets; what the sockets
# report comes back as NetEvents, each delivered by a task of its own (the
# machine is held while a Vm program runs, so delivery must wait its turn).
@unsafe def net_deliver(+mc: Chan(M.Machine), +done: Chan(U32), ev: V.NetEvent) -> IO(Unit):
  do IO<Unit>:
    m0 : M.Machine <- take(mc)
    m1 : M.Machine <- interp(Rt.Route.none(), mc, done, M.Machine, M.Machine.net_event(m0, ev))
    put(mc, m1)

def net_slirp(m: M.Machine) -> Nt.Slirp:
  match m:
    case M.Machine{ps, u, ui, ds, ls, r, ri, n, fl}:
      n

# Whether a reader may read on: few frames pending for the guest, and (a
# TCP reader, not udp) its connection queues less than Nt.Slirp.queue_cap
# bytes for the guest.
def net_room(+m: M.Machine, udp: Bool, +conn: U32) -> Bool:
  U32.is_lt(M.Machine.net_backlog(m), 64) && (udp || Nt.Slirp.may_read(net_slirp(m), conn))

# Backpressure: the link to the guest must stay lossless, so a reader waits
# as long as net_room says no (looking again after 2 ms, then less often,
# at least every 16 ms); it never reads on regardless.
@unsafe def net_wait(+mc: Chan(M.Machine), +udp: Bool, +conn: U32, +ms: U32) -> IO(Unit):
  do IO<Unit>:
    +m : M.Machine <- take(mc)
    put(mc, m)
    net_wait.go(net_room(m, udp, conn), mc, udp, conn, ms)

@unsafe def net_wait.go(ok: Bool, +mc: Chan(M.Machine), +udp: Bool, +conn: U32, +ms: U32) -> IO(Unit):
  match ok:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      do IO<Unit>:
        IO.sleep(ms)
        net_wait(mc, udp, conn, U32.min((ms * 2 : U32), 16))

@unsafe def tcp_reader.got(eof: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32, bs: +List<U32>) -> IO(Unit):
  match eof:
    case True{}:
      net_deliver(mc, done, V.TcpEof{conn})
    case False{}:
      do IO<Unit>:
        net_deliver(mc, done, V.TcpData{conn, bs})
        net_wait(mc, False{}, conn, 2)
        tcp_reader(mc, done, conn)

@unsafe def tcp_reader.small(+mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  do IO<Unit>:
    +bs : +List<U32> <- H.Hvf.tcp_recv(conn)
    tcp_reader.got(List.is_empty(&2, U32, bs), mc, done, conn, bs)

@unsafe def tcp_reader.held(eof: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32, n: U32) -> IO(Unit):
  match eof:
    case True{}:
      net_deliver(mc, done, V.TcpEof{conn})
    case False{}:
      do IO<Unit>:
        net_deliver(mc, done, V.TcpReady{conn, n})
        tcp_reader(mc, done, conn)

@unsafe def tcp_reader.mode(big: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match big:
    case True{}:
      do IO<Unit>:
        +n : U32 <- H.Hvf.tcp_fill(conn)
        tcp_reader.held(U32.is_zero(n), mc, done, conn, n)
    case False{}:
      tcp_reader.small(mc, done, conn)

# A connection's reader. A guest that takes 64 KiB segments gets the host's
# data as V.TcpReady: up to 65495 bytes held on the host, moved into guest
# memory when delivered (Hvf.tcp_fill waits for that before it reads more).
# Otherwise the bytes go through the NAT as V.TcpData.
@unsafe def tcp_reader(+mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  do IO<Unit>:
    +m : M.Machine <- take(mc)
    put(mc, m)
    tcp_reader.mode(M.Machine.net_big(m), mc, done, conn)

@unsafe def tcp_task.connected(ok: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match ok:
    case True{}:
      do IO<Unit>:
        net_deliver(mc, done, V.TcpConnected{conn})
        tcp_reader(mc, done, conn)
    case False{}:
      do IO<Unit>:
        _ : U32 <- H.Host.tcp_close(conn)
        net_deliver(mc, done, V.TcpRefused{conn})

@unsafe def tcp_task(+mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  do IO<Unit>:
    rc : U32 <- H.Hvf.tcp_wait(conn)
    tcp_task.connected(U32.is_zero(rc), mc, done, conn)

# A NAT connection's flusher: the host sends the guest's pending data as
# the socket takes it and answers what it sees (Hvf.tcp_flush); the flusher
# decides (src/net/flush.bend) and tells the NAT when the pending data
# blocks or unblocks it, or when the connection was reset. blocked: the NAT
# was told TcpBlocked; park: wait for the socket before looking again.
@unsafe def tcp_flusher.act(a: Fl.Act, +blocked: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match a:
    case Fl.FWait{}:
      tcp_flusher(mc, done, conn, blocked, 1)
    case Fl.FBlock{}:
      do IO<Unit>:
        net_deliver(mc, done, V.TcpBlocked{conn})
        tcp_flusher(mc, done, conn, True{}, 0)
    case Fl.FUnblock{}:
      do IO<Unit>:
        net_deliver(mc, done, V.TcpUnblocked{conn})
        tcp_flusher(mc, done, conn, False{}, 0)
    case Fl.FShut{}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_flush_act(conn, 3)
        tcp_flusher(mc, done, conn, blocked, 0)
    case Fl.FEnd{}:
      do IO<Unit>:
        +more : U32 <- H.Hvf.tcp_flush_act(conn, 0)
        tcp_flusher.again(U32.is_ne(more, 0), blocked, mc, done, conn)
    case Fl.FClosed{}:
      do IO<Unit>:
        +more : U32 <- H.Hvf.tcp_flush_act(conn, 2)
        tcp_flusher.again(U32.is_ne(more, 0), blocked, mc, done, conn)
    case Fl.FReset{quiet}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_flush_act(conn, 1)
        tcp_flusher.reset(quiet, mc, done, conn)

# Guest data arrived between the facts and the end: the flusher goes on.
@unsafe def tcp_flusher.again(more: Bool, +blocked: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match more:
    case True{}:
      tcp_flusher(mc, done, conn, blocked, 0)
    case False{}:
      IO.pure(Unit, Unit{})

def tcp_flusher.reset(quiet: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match quiet:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      net_deliver(mc, done, V.TcpReset{conn})

@unsafe def tcp_flusher.saw(f: Maybe<&2, Fl.Facts>, +blocked: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match f:
    case None{}:
      IO.pure(Unit, Unit{})
    case Some{+facts}:
      tcp_flusher.act(Fl.Flush.decide(facts, blocked, Lim.Lim.default()), blocked, mc, done, conn)

@unsafe def tcp_flusher(+mc: Chan(M.Machine), +done: Chan(U32), +conn: U32, +blocked: Bool, park: U32) -> IO(Unit):
  do IO<Unit>:
    ws : +List<U32> <- H.Hvf.tcp_flush(conn, park)
    tcp_flusher.saw(Fl.Flush.facts(ws), blocked, mc, done, conn)

# A UDP flow's receiver (flow: its number, Hvf.udp_send): datagrams for
# guest port sport, as the guest's frames leave room; it ends when the flow
# closes.
# The host says the flow went idle: src/net/udpflow.bend decides it closes.
@unsafe def udp_task.idle(close: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +flow: U32, +sport: U32) -> IO(Unit):
  match close:
    case True{}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.udp_close(flow)
        return Unit{}
    case False{}:
      udp_task(mc, done, flow, sport)

@unsafe def udp_task.got(stop: Bool, idle: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +flow: U32, +sport: U32, +ws: +List<U32>) -> IO(Unit):
  match stop idle:
    case True{} _:
      IO.pure(Unit, Unit{})
    case False{} True{}:
      udp_task.idle(Uf.Udp.idle(U.U64{H.Host.first(List.drop(&2, U32, ws, 1n)), H.Host.first(List.drop(&2, U32, ws, 2n))}, Lim.Lim.default()), mc, done, flow, sport)
    case False{} False{}:
      do IO<Unit>:
        dns : U32 <- H.Hvf.dns()
        net_deliver(mc, done, V.UdpData{Ad.Addr.to_guest(H.Host.first(ws), dns), H.Host.first(List.drop(&2, U32, ws, 1n)), sport, List.drop(&2, U32, ws, 2n)})
        net_wait(mc, True{}, 0, 2)
        udp_task(mc, done, flow, sport)

@unsafe def udp_task(+mc: Chan(M.Machine), +done: Chan(U32), +flow: U32, +sport: U32) -> IO(Unit):
  do IO<Unit>:
    +ws : +List<U32> <- H.Hvf.udp_recv(flow)
    udp_task.got(List.is_empty(&2, U32, ws), U32.is_eq(H.Host.first(ws), 4294967295), mc, done, flow, sport, ws)

@unsafe def net_cmd.connect(ok: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match ok:
    case True{}:
      IO.spawn(Unit, tcp_task(mc, done, conn))
    case False{}:
      IO.spawn(Unit, net_deliver(mc, done, V.TcpRefused{conn}))

# A flow closed to make room (src/net/udpflow.bend, Udp.evict).
def net_cmd.evict(m: Maybe<&2, U32>) -> IO(Unit):
  match m:
    case None{}:
      IO.pure(Unit, Unit{})
    case Some{flow}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.udp_close(flow)
        return Unit{}

def resolver.got(r: File & Result<&1, &1, U32 & String, String>) -> IO(String):
  match r:
    case (f, got):
      do IO<String>:
        File.close(f)
        return Result.default(&1, &1, U32 & String, String, got, "")

def resolver.opened(r: Result<&1, &1, U32 & String, File>) -> IO(String):
  match r:
    case Fail{e}:
      IO.pure(String, "")
    case Done{f}:
      do IO<String>:
        got : File & Result<&1, &1, U32 & String, String> <- File.read(f, 65536)
        resolver.got(got)

# The host's resolver, for the guest's DNS server 10.0.2.3 (src/net/addr.bend).
def resolver() -> IO(Unit):
  do IO<Unit>:
    r : Result<&1, &1, U32 & String, File> <- File.open("/etc/resolv.conf", "r")
    text : String <- resolver.opened(r)
    _ : U32 <- H.Hvf.set_dns(Ad.Addr.nameserver(text))
    return Unit{}

# The host address of the guest's destination ip; the resolver is read
# again first when ip is the DNS server (src/net/addr.bend, Addr.reread).
def nat_dns.go(again: Bool) -> IO(U32):
  match again:
    case True{}:
      do IO<U32>:
        resolver()
        d : U32 <- H.Hvf.dns()
        return d
    case False{}:
      H.Hvf.dns()

def nat_dns(+ip: U32) -> IO(U32):
  nat_dns.go(Ad.Addr.reread(ip))


@unsafe def net_cmd.udp(fresh: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +flow: U32, +sport: U32) -> IO(Unit):
  match fresh:
    case True{}:
      do IO<Unit>:
        IO.spawn(Unit, udp_task(mc, done, flow, sport))
        ages : +List<U32> <- H.Hvf.udp_ages()
        net_cmd.evict(Uf.Udp.evict(Uf.Udp.ages(ages), flow, Lim.Lim.default()))
    case False{}:
      IO.pure(Unit, Unit{})

# Guest data the socket did not take at once waits on the host: a flusher
# starts when the send says so.
@unsafe def net_cmd.sent(flush: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match flush:
    case True{}:
      IO.spawn(Unit, tcp_flusher(mc, done, conn, False{}, 0))
    case False{}:
      IO.pure(Unit, Unit{})

@unsafe def net_cmd(+mc: Chan(M.Machine), +done: Chan(U32), cmd: V.NetCmd) -> IO(Unit):
  match cmd:
    case V.TcpConnect{+conn, +ip, port}:
      do IO<Unit>:
        dns : U32 <- nat_dns(ip)
        rc : U32 <- H.Hvf.tcp_connect(conn, Ad.Addr.to_host(ip, dns), port)
        net_cmd.connect(U32.is_zero(rc), mc, done, conn)
    case V.TcpSend{+conn, bs}:
      do IO<Unit>:
        rc : U32 <- H.Host.nat_send(conn, bs)
        net_cmd.sent(U32.is_eq(rc, 1), mc, done, conn)
    case V.TcpShutdown{conn}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_shutdown(conn)
        return Unit{}
    case V.TcpClose{conn}:
      do IO<Unit>:
        _ : U32 <- H.Host.tcp_close(conn)
        return Unit{}
    case V.TcpAbort{conn}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_abort(conn)
        return Unit{}
    case V.UdpSend{+sport, +ip, +port, bs}:
      do IO<Unit>:
        dns : U32 <- nat_dns(ip)
        +hip : U32 = Ad.Addr.to_host(ip, dns)
        +flows : +List<U32> <- H.Hvf.udp_flows()
        +rc : U32 <- H.Hvf.udp_send(Uf.Udp.find(flows, sport, hip, port), sport, hip, port, bs)
        net_cmd.udp(U32.is_ne(rc, 0) && U32.is_ne(rc, 4294967295), mc, done, rc, sport)
    case V.TcpSendStaged{+conn, slot}:
      do IO<Unit>:
        rc : U32 <- H.Host.tcp_send_staged(conn, slot)
        net_cmd.sent(U32.is_eq(rc, 1), mc, done, conn)
    case V.StageDrop{slot}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.stage_drop(slot)
        return Unit{}
    case V.TcpRelease{conn}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_release(conn)
        return Unit{}
    case V.TcpAccepted{+conn}:
      IO.spawn(Unit, tcp_reader(mc, done, conn))
    case V.LanSend{+dst, iovs}:
      lan_send(List.is_empty(&2, U32, dst), dst, H.Host.iovs(iovs))
    case V.LanRelease{}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.lan_release()
        return Unit{}

# Management: pause, resume and snapshots, from the console escapes
# (Ctrl-A p / s) and the control socket (--control PATH).
# ==============================================================

# Waits until no vCPU is inside the guest (they stop at the pause gate).
@unsafe def wait_stopped(fuel: Nat) -> IO(Unit):
  match fuel:
    case 0n:
      IO.pure(Unit, Unit{})
    case 1n+f:
      do IO<Unit>:
        +st : +List<U32> <- H.Hvf.pause_state()
        wait_stopped.go(U32.is_zero(H.Host.first(List.drop(&2, U32, st, 1n))), f)

@unsafe def wait_stopped.go(done: Bool, fuel: Nat) -> IO(Unit):
  match done:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      do IO<Unit>:
        IO.sleep(1)
        wait_stopped(fuel)

@unsafe def pause_vm() -> IO(U32):
  do IO<U32>:
    was : U32 <- H.Hvf.pause()
    wait_stopped(10000n)
    return was

# Resumes the vCPUs; a hibernated VM is no longer one (Hvf.hib_mark).
def resume_vm() -> IO(U32):
  do IO<U32>:
    _ : U32 <- H.Hvf.hib_mark(2)
    H.Hvf.resume()

def resume_if(was_running: Bool) -> IO(Unit):
  match was_running:
    case True{}:
      do IO<Unit>:
        _ : U32 <- resume_vm()
        return Unit{}
    case False{}:
      IO.pure(Unit, Unit{})

# Writes what Hvf.snap_save holds as src/vmm/snapfile.bend lays it out;
# EFBIG (27) when a loader would refuse the file.
def snap.commit(path: String, plan: Maybe<&2, +List<Sf.Piece>>) -> IO(U32):
  match plan:
    case None{}:
      do IO<U32>:
        _ : U32 <- H.Hvf.snap_drop()
        return 27
    case Some{ps}:
      H.Hvf.snap_commit(path, Con{Hf.Files.private(), Sf.Snapf.pieces.wire(ps)})

# A written snapshot (rc 0) renamed into place.
def snap.place(ok: Bool, rc: U32, tmp: String, path: String) -> IO(U32):
  match ok:
    case True{}:
      H.Hvf.rename(tmp, path)
    case False{}:
      IO.pure(U32, rc)

# A snapshot in place (ok): guest RAM maps it from now on, where its plan put
# RAM (Snapf.rebase says why). A refusal leaves RAM as it was: the snapshot
# stands either way.
# (private: a hibernate file, removed at once and this VM's alone, which
# the next hibernate may update in place: Hvf.hib_update)
def snap.rebase.at(+path: String, at: Maybe<&2, U.U64>, +private: Bool) -> IO(U32):
  match at:
    case None{}:
      IO.pure(U32, 0)
    case Some{+o}:
      H.Hvf.snap_rebase(path, U.U64.hi(o), U.U64.lo(o), Bool.to_u32(private))

def snap.rebase(ok: Bool, +path: String, at: Maybe<&2, U.U64>) -> IO(U32):
  match ok:
    case True{}:
      snap.rebase.at(path, at, False{})
    case False{}:
      IO.pure(U32, 0)

# Disk snapshots (src/vmm/disksnap.bend plans them): the host's steps, in
# order, until one fails (0, or its errno).
def dsnap.step(s: Ds.Step) -> IO(U32):
  match s:
    case Ds.DClone{from, to}:
      H.Hvf.clone(from, to, Bool.to_u32(Ds.Dsnap.copy_fallback()))
    case Ds.DRename{from, to}:
      H.Hvf.rename(from, to)
    case Ds.DRemove{p}:
      do IO<U32>:
        _ : U32 <- H.Hvf.remove(p)
        return 0

def dsnap.run(ss: List<Ds.Step>, +rc: U32) -> IO(U32):
  match ss:
    case Nil{}:
      IO.pure(U32, rc)
    case Con{s, rest}:
      do IO<U32>:
        +r : U32 <- Bool.pick(IO(U32), U32.is_eq(rc, 0), dsnap.step(s), IO.pure(U32, rc))
        dsnap.run(rest, r)

# Every open image's writes reach the host's disk before it is cloned.
def dsnap.flush(n: Nat) -> IO(Unit):
  match n:
    case 0n:
      IO.pure(Unit, Unit{})
    case 1n+(+k):
      do IO<Unit>:
        _ : U32 <- H.Hvf.disk_flush(U32.from_nat(k))
        dsnap.flush(k)

# This VM's writable disks (its command line's --disk).
def dsnap.disks() -> IO(List<Ds.DiskAt>):
  do IO<List<Ds.DiskAt>>:
    args : List<String> <- H.Hvf.args()
    prog : U32 <- H.Hvf.prog()
    return Ds.Dsnap.writable(Op.Opts.disk(Op.Opts.parse(List.drop(&1, String, args, U32.to_nat(prog)), Op.Opts.default())))

# The GEN of the snapshot at a path now ("" when there is none, or it has no
# disk copies): its saved command line, read with the header's help.
def dsnap.old.args(got: File & Result<&1, &1, U32 & String, List<&2, U32>>) -> IO(String):
  match got:
    case (f, Done{bs}):
      do IO<String>:
        File.close(f)
        return Ds.Dsnap.gen_of(Ds.Dsnap.args(bs))
    case (f, Fail{e}):
      do IO<String>:
        File.close(f)
        return ""

def dsnap.old.head(got: File & Result<&1, &1, U32 & String, List<&2, U32>>) -> IO(String):
  match got:
    case (f, Done{h}):
      do IO<String>:
        more : File & Result<&1, &1, U32 & String, List<&2, U32>> <- File.read_at(f, 40, Ds.Dsnap.args_len(h))
        dsnap.old.args(more)
    case (f, Fail{e}):
      do IO<String>:
        File.close(f)
        return ""

def dsnap.old.opened(r: Result<&1, &1, U32 & String, File>) -> IO(String):
  match r:
    case Fail{e}:
      IO.pure(String, "")
    case Done{f}:
      do IO<String>:
        got : File & Result<&1, &1, U32 & String, List<&2, U32>> <- File.read_at(f, 0, 40)
        dsnap.old.head(got)

def dsnap.old(path: String) -> IO(String):
  do IO<String>:
    r : Result<&1, &1, U32 & String, File> <- File.open(path, "r")
    dsnap.old.opened(r)

# The snapshot written, once every disk was copied (else none, and the
# copies' error).
def snap.commit.if(ok: Bool, +rc: U32, path: String, plan: Maybe<&2, +List<Sf.Piece>>) -> IO(U32):
  match ok:
    case True{}:
      snap.commit(path, plan)
    case False{}:
      do IO<U32>:
        _ : U32 <- H.Hvf.snap_drop()
        return rc

# After a failed snapshot, its copies' temporary files go; after one in
# place, the copies of the snapshot it replaced.
def dsnap.after(ok: Bool, +dst: String, +old: String, +gen: String) -> IO(U32):
  match ok:
    case True{}:
      do IO<U32>:
        ds : List<Ds.DiskAt> <- dsnap.disks()
        dsnap.run(Ds.Dsnap.drop(dst, old, gen, ds), 0)
    case False{}:
      do IO<U32>:
        ds : List<Ds.DiskAt> <- dsnap.disks()
        dsnap.run(Ds.Dsnap.unsave(dst, gen, ds), 0)

# Pauses (if running), writes the snapshot while holding the machine, and
# resumes if it was running. Each writable disk is kept with it
# (src/vmm/disksnap.bend): copied first, its GEN in the saved command line,
# the copies placed before the snapshot. Answers 0 or an errno.
@unsafe def snapshot.take(+mc: Chan(M.Machine), +path: String) -> IO(U32):
  do IO<U32>:
    +was : U32 <- pause_vm()
    +m : M.Machine <- take(mc)
    # (snapshot DIR/: a snapshot folder, its memory DIR/memory and its
    # disks DIR/disk<i>, src/vmm/snapdir.bend)
    +folder : Bool = Ds.Dsnap.folder(path)
    +dst : String = Bool.pick(String, folder, path ++ "memory", path)
    +tmp : String = Sf.Snapf.tmp(dst)
    +now : U.U64 <- H.Host.now()
    +gen : String = Bool.pick(String, folder, Ds.Dsnap.folder_gen(), U32.show(U.U64.lo(now)))
    +old : String <- dsnap.old(dst)
    dsnap.flush(8n)
    ds0 : List<Ds.DiskAt> <- dsnap.disks()
    +none : Bool = List.is_empty(&1, Ds.DiskAt, ds0)
    ds1 : List<Ds.DiskAt> <- dsnap.disks()
    +copied : U32 <- dsnap.run(Ds.Dsnap.save(dst, gen, ds1), 0)
    args : List<String> <- H.Hvf.args()
    +orig : +List<U32> = args_bytes(args)
    _ : U32 <- H.Hvf.set_args(Bool.pick(+List<U32>, none, orig, List.append(&2, U32, orig, args_bytes([Ds.Dsnap.flag(), gen]))))
    +sizes : +List<U32> <- H.Hvf.snap_save(Snap.Snap.encode(m))
    +plan : Maybe<&2, +List<Sf.Piece>> = Sf.Snapf.plan_of(Sf.Snapf.sizes(sizes))
    +wrote : U32 <- snap.commit.if(U32.is_zero(copied), copied, tmp, plan)
    _ : U32 <- H.Hvf.set_args(orig)
    ds2 : List<Ds.DiskAt> <- dsnap.disks()
    +placed : U32 <- dsnap.run(Ds.Dsnap.place(dst, gen, ds2), wrote)
    +rc : U32 <- snap.place(U32.is_zero(placed), placed, tmp, dst)
    _ : U32 <- snap.rebase(U32.is_zero(rc) && Sf.Snapf.rebase(), dst, Sf.Snapf.plan_ram(plan))
    _ : U32 <- dsnap.after(U32.is_zero(rc), dst, old, gen)
    put(mc, m)
    resume_if(U32.is_zero(was))
    return rc

# Not with --pmem: the file could be another one by the time of the restore.
# 95 is EOPNOTSUPP.
@unsafe def snapshot.if(pmem: Bool, +mc: Chan(M.Machine), +path: String) -> IO(U32):
  match pmem:
    case True{}:
      IO.pure(U32, 95)
    case False{}:
      snapshot.take(mc, path)

@unsafe def snapshot(+mc: Chan(M.Machine), +path: String) -> IO(U32):
  do IO<U32>:
    +units : U32 <- H.Hvf.pmem("", 0, 0)
    snapshot.if(U32.is_ne(units, 0), mc, path)

# The hibernate file once RAM maps it (rc 0): removed at once, so none is
# left behind, a crash included; RAM keeps it open (Hvf.snap_rebase), and
# its space comes back when the next snapshot or the VM's exit lets it go.
def hibernate.unlink(ok: Bool, +path: String, +rc: U32) -> IO(U32):
  match ok:
    case True{}:
      do IO<U32>:
        _ : U32 <- H.Hvf.remove(path)
        return 0
    case False{}:
      IO.pure(U32, rc)

# The paused VM keeps its machine state in memory. Keep snap_save's
# rendezvous with the vCPU threads but skip encoding the machine and
# writing device state to the private RAM file.
@unsafe def hibernate.write(+path: String) -> IO(U32):
  do IO<U32>:
    +tmp : String = Sf.Snapf.tmp(path)
    _ : +List<U32> <- H.Hvf.snap_save([])
    +plan : Maybe<&2, +List<Sf.Piece>> = Some{Sf.Snapf.hibernate()}
    +wrote : U32 <- snap.commit(tmp, plan)
    +placed : U32 <- snap.place(U32.is_zero(wrote), wrote, tmp, path)
    +mapped : U32 <- Bool.pick(IO(U32), U32.is_zero(placed), snap.rebase.at(path, Sf.Snapf.plan_ram(plan), True{}), IO.pure(U32, placed))
    +rc : U32 <- hibernate.unlink(U32.is_zero(placed), path, mapped)
    return Bool.pick(U32, U32.is_zero(placed), mapped, placed)

# hibernate PATH: pauses (if running) and stays paused, and the VM's RAM
# leaves the host's memory into a file guest RAM maps. When RAM maps the
# last hibernate's file still, the pages written since go into it in place
# (Hvf.hib_update: Linux, on any file system); else a new file at PATH
# (macOS: a clone of the last one with only what changed written). resume
# continues the VM. Answers 0 or an errno.
@unsafe def hibernate(+mc: Chan(M.Machine), +path: String) -> IO(U32):
  do IO<U32>:
    _ : U32 <- pause_vm()
    +m : M.Machine <- take(mc)
    +up : U32 <- H.Hvf.hib_update()
    +rc : U32 <- Bool.pick(IO(U32), U32.is_zero(up), IO.pure(U32, 0), hibernate.write(path))
    _ : U32 <- H.Hvf.hib_mark(Bool.pick(U32, U32.is_zero(rc), 1, 0))
    put(mc, m)
    return rc

def reply_rc(+rc: U32, ok: String) -> String:
  Bool.pick(String, U32.is_zero(rc), ok, "error " ++ U32.show(rc))

# A keyboard or pointer report into the machine (M.Machine.hid).
@unsafe def display.hid(+mc: Chan(M.Machine), +done: Chan(U32), ev: In.Hid) -> IO(Unit):
  do IO<Unit>:
    m0 : M.Machine <- take(mc)
    m1 : M.Machine <- interp(Rt.Route.none(), mc, done, M.Machine, M.Machine.hid(m0, ev))
    put(mc, m1)

@unsafe def type_keys(+mc: Chan(M.Machine), +done: Chan(U32), evs: +List<In.Hid>) -> IO(Unit):
  match evs:
    case Nil{}:
      IO.pure(Unit, Unit{})
    case Con{ev, rest}:
      do IO<Unit>:
        display.hid(mc, done, ev)
        type_keys(mc, done, rest)

# The guest's power button: KEY_POWER (116) pressed and released on the
# virtio keyboard; a guest that handles it (systemd-logind, acpid) shuts
# down and powers off.
@unsafe def power_button(+mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  type_keys(mc, done, [In.HidKey{116, True{}}, In.HidKey{116, False{}}])

# status json, with the balloon's target and count when there is one.
def status_json(paused: Bool, info: Maybe<&2, Bl.Bal>) -> String:
  match info:
    case None{}:
      Ctl.Ctl.status_json(paused)
    case Some{+b}:
      Ctl.Ctl.status_json_kept(paused, Bl.Balloon.target(b), Bl.Balloon.actual(b), Bl.Balloon.kept(b))

def balloon_reply(has: Bool, info: Maybe<&2, Bl.Bal>) -> String:
  match info:
    case None{}:
      Ctl.Ctl.no_balloon()
    case Some{+b}:
      Ctl.Ctl.balloon_reply(Bl.Balloon.target(b), Bl.Balloon.actual(b))

# A pack's restore check (Machine.pack_check): it opens files and nothing
# else, so this runs it before the machine exists.
@unsafe def pack_check.run(m: V.Vm<String>) -> IO(String):
  match m:
    case V.VmRet{x}:
      IO.pure(String, x)
    case V.VmPackOpen{slot, key, path, k}:
      do IO<String>:
        ws : +List<U32> <- H.Hvf.pack_open(slot, key, path, Acc.Access.pack_flags())
        pack_check.run(k(ws))
    case _:
      IO.pure(String, "the pack's check asked for something else")

@unsafe def pack_check(m: Maybe<&2, M.Machine>) -> IO(String):
  match m:
    case None{}:
      IO.pure(String, "")
    case Some{mc}:
      pack_check.run(M.Machine.pack_check(mc))

# pack add, pack drop (src/vmm/machine.bend decides; the reply is its).
@unsafe def command.pack(+mc: Chan(M.Machine), +done: Chan(U32), prog: M.Machine -> V.Vm<M.PackDone>) -> IO(String):
  do IO<String>:
    m0 : M.Machine <- take(mc)
    r : M.PackDone <- interp(Rt.Route.none(), mc, done, M.PackDone, prog(m0))
    command.pack.fin(mc, r)

@unsafe def command.pack.fin(+mc: Chan(M.Machine), r: M.PackDone) -> IO(String):
  match r:
    case M.PackDone{m1, reply}:
      do IO<String>:
        put(mc, m1)
        return reply

def pack_json(m: Maybe<&2, Pk.Pack>) -> String:
  match m:
    case None{}:
      ""
    case Some{pk}:
      Pk.Pack.json(pk)

# A control command (src/vmm/control.bend says which a line is), carried out.
@unsafe def command.run(c: Ctl.Cmd, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(String):
  match c:
    case Ctl.CPause{}:
      do IO<String>:
        _ : U32 <- pause_vm()
        return "paused"
    case Ctl.CResume{}:
      do IO<String>:
        _ : U32 <- resume_vm()
        return "running"
    case Ctl.CSnapshot{path}:
      do IO<String>:
        +rc : U32 <- snapshot(mc, path)
        return reply_rc(rc, "saved")
    case Ctl.CHibernate{path}:
      do IO<String>:
        +rc : U32 <- hibernate(mc, path)
        return reply_rc(rc, "hibernated")
    case Ctl.CStatus{}:
      do IO<String>:
        +st : +List<U32> <- H.Hvf.pause_state()
        return Bool.pick(String, U32.is_zero(H.Host.first(st)), "running", "paused")
    case Ctl.CStatusJson{}:
      do IO<String>:
        +st : +List<U32> <- H.Hvf.pause_state()
        +m : M.Machine <- take(mc)
        +info : Maybe<&2, Bl.Bal> = M.Machine.balloon_info(m)
        +pj : String = pack_json(M.Machine.pack(m))
        put(mc, m)
        +res : U32 <- H.Hvf.ram_kib(0)
        +comp : U32 <- H.Hvf.ram_kib(1)
        ex : +List<U32> <- H.Hvf.exit_counts()
        +paused : Bool = Bool.not(U32.is_zero(H.Host.first(st)))
        +hib : U32 <- H.Hvf.hib_mark(0)
        return Ctl.Ctl.with_exits(Ctl.Ctl.with_pack(Ctl.Ctl.with_ram(Ctl.Ctl.with_hibernated(status_json(paused, info), paused && U32.is_ne(hib, 0)), res, comp), pj), ex)
    case Ctl.CBalloon{mib}:
      do IO<String>:
        +m0 : M.Machine <- take(mc)
        +has : Bool = Maybe.is_some(&2, Bl.Bal, M.Machine.balloon_info(m0))
        +m1 : M.Machine <- interp(Rt.Route.none(), mc, done, M.Machine, M.Machine.balloon(m0, Ctl.Ctl.mib_pages(mib)))
        +info : Maybe<&2, Bl.Bal> = M.Machine.balloon_info(m1)
        put(mc, m1)
        return balloon_reply(has, info)
    case Ctl.CPackAdd{path}:
      command.pack(mc, done, m => M.Machine.pack_add(m, path))
    case Ctl.CPackDrop{off}:
      command.pack(mc, done, m => M.Machine.pack_drop(m, off))
    case Ctl.CPackList{}:
      do IO<String>:
        +m : M.Machine <- take(mc)
        +pj : String = pack_json(M.Machine.pack(m))
        put(mc, m)
        return Bool.pick(String, String.is_empty(pj), Pk.Pack.no_pack(), pj)
    case Ctl.CBalloonAuto{}:
      do IO<String>:
        +m0 : M.Machine <- take(mc)
        +has : Bool = M.Machine.auto_balloon(m0)
        put(mc, M.Machine.balloon_auto(m0))
        return Bool.pick(String, has, "balloon auto", "error: no automatic balloon (start the VM with --balloon auto)")
    case Ctl.CQuit{}:
      do IO<String>:
        _ : Result<&1, &1, U32, Unit> <- Chan.send(U32, done, 0)
        return "bye"
    case Ctl.CScreendump{path}:
      do IO<String>:
        +rc : U32 <- H.Hvf.fb_dump(path, Hf.Files.private())
        return reply_rc(rc, "saved")
    case Ctl.CPointer{x, y}:
      do IO<String>:
        display.hid(mc, done, In.HidMove{x, y})
        return "moved"
    case Ctl.CPointerUsage{}:
      IO.pure(String, Ctl.Ctl.pointer_usage())
    case Ctl.CType{text}:
      do IO<String>:
        type_keys(mc, done, Km.Keymap.typing(B.Bytes.of_string(text), False{}))
        return "typed"
    case Ctl.CNet{}:
      do IO<String>:
        +m : M.Machine <- take(mc)
        put(mc, m)
        holds : +List<U32> <- H.Hvf.net_holds()
        dns : U32 <- H.Hvf.dns()
        return M.Machine.net_show(m) ++ "\nresolver (10.0.2.3 on the host, read from /etc/resolv.conf at each query): " ++ Ad.Addr.show(dns) ++ "\nheld on the host [conn, bytes, parked]...: " ++ List.show(~&2, ~U32, ~U32.show, holds)
    case Ctl.CPowerdown{}:
      do IO<String>:
        power_button(mc, done)
        return "powering down"
    case Ctl.CUnknown{}:
      IO.pure(String, Ctl.Ctl.usage())
    case Ctl.CBad{why}:
      IO.pure(String, why)

@unsafe def ctl_loop.got(got: Maybe<&2, Ctl.Cmd>, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match got:
    case None{}:
      IO.pure(Unit, Unit{})
    case Some{c}:
      do IO<Unit>:
        r : String <- command.run(c, mc, done)
        _ : U32 <- H.Hvf.ctl_reply(r)
        ctl_loop(mc, done)

@unsafe def ctl_loop(+mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    bs : +List<U32> <- H.Hvf.ctl_next(Ck.Clients.deadline_ms())
    ctl_loop.got(Ctl.Ctl.frame(bs), mc, done)

# A console escape: p toggles pause, s snapshots to ./bend-vmm.snap, h
# prints the keys.
@unsafe def escape.run(is_p: Bool, is_s: Bool, paused: Bool, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match is_p is_s paused:
    case True{} _ True{}:
      do IO<Unit>:
        _ : U32 <- resume_vm()
        log_err("\r\n[bend-vmm] resumed\r")
    case True{} _ False{}:
      do IO<Unit>:
        _ : U32 <- pause_vm()
        log_err("\r\n[bend-vmm] paused (Ctrl-A p resumes)\r")
    case False{} True{} _:
      do IO<Unit>:
        +rc : U32 <- snapshot(mc, "bend-vmm.snap")
        log_err("\r\n[bend-vmm] snapshot ./bend-vmm.snap: " ++ reply_rc(rc, "saved") ++ "\r")
    case False{} False{} _:
      log_err("\r\n[bend-vmm] Ctrl-A: p pause/resume, s snapshot, x quit, Ctrl-A send Ctrl-A\r")

# vsock: the device's commands run on Unix sockets (host/hvf.c); what the
# sockets report comes back as VsockEvents, each delivered by its own task.
# The LAN NIC's receiver: the host holds a frame another VM sent (once the
# last one is released) and the device copies it into the guest's buffers
# (VmLanToRam, then LanRelease). Without a LAN it parks for good.
@unsafe def lan_loop(+mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    len : U32 <- H.Hvf.lan_recv()
    m0 : M.Machine <- take(mc)
    m1 : M.Machine <- interp(Rt.Route.none(), mc, done, M.Machine, M.Machine.lan(m0, len))
    put(mc, m1)
    lan_loop(mc, done)

@unsafe def vs_deliver(+mc: Chan(M.Machine), +done: Chan(U32), ev: V.VsockEvent) -> IO(Unit):
  do IO<Unit>:
    m0 : M.Machine <- take(mc)
    m1 : M.Machine <- interp(Rt.Route.none(), mc, done, M.Machine, M.Machine.vsock_event(m0, ev))
    put(mc, m1)

# A vsock connection's reader: the host holds what the program sent (up to
# Hvf.tcp_fill's buffer) and the device copies it into the guest's buffers
# (VmVsToRam); once all of it is out (VsRelease) the host reads again, so the
# guest's pace holds the program back. EOF or an error ends it.
@unsafe def vs_reader.got(eof: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32, +n: U32) -> IO(Unit):
  match eof:
    case True{}:
      vs_deliver(mc, done, V.VsEof{conn})
    case False{}:
      do IO<Unit>:
        vs_deliver(mc, done, V.VsReady{conn, n})
        vs_reader(mc, done, conn)

@unsafe def vs_reader(+mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  do IO<Unit>:
    +n : U32 <- H.Hvf.tcp_fill(vkey(conn))
    vs_reader.got(U32.is_zero(n), mc, done, conn, n)

@unsafe def vs_task.connected(ok: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match ok:
    case True{}:
      do IO<Unit>:
        vs_deliver(mc, done, V.VsConnected{conn})
        vs_reader(mc, done, conn)
    case False{}:
      do IO<Unit>:
        _ : U32 <- H.Host.tcp_close(vkey(conn))
        vs_deliver(mc, done, V.VsRefused{conn})

@unsafe def vs_task(+mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  do IO<Unit>:
    rc : U32 <- H.Hvf.tcp_wait(vkey(conn))
    vs_task.connected(U32.is_zero(rc), mc, done, conn)

@unsafe def vs_connect.go(ok: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match ok:
    case True{}:
      IO.spawn(Unit, vs_task(mc, done, conn))
    case False{}:
      IO.spawn(Unit, vs_deliver(mc, done, V.VsRefused{conn}))

# A vsock connection's flusher: the host program's socket takes the guest's
# data when it can (Hvf.nat_send queues the rest, as for the NAT), so a
# program that stops reading never holds the event loop. While it is behind
# the guest gets no credit (VsBlocked, VsUnblocked); if it stays stuck past
# the host's limits the socket is reset and the guest sees the host side end.
@unsafe def vs_flusher.act(a: Fl.Act, +blocked: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match a:
    case Fl.FWait{}:
      vs_flusher(mc, done, conn, blocked, 1)
    case Fl.FBlock{}:
      do IO<Unit>:
        vs_deliver(mc, done, V.VsBlocked{conn})
        vs_flusher(mc, done, conn, True{}, 0)
    case Fl.FUnblock{}:
      do IO<Unit>:
        vs_deliver(mc, done, V.VsUnblocked{conn})
        vs_flusher(mc, done, conn, False{}, 0)
    case Fl.FShut{}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_flush_act(vkey(conn), 3)
        vs_flusher(mc, done, conn, blocked, 0)
    case Fl.FEnd{}:
      do IO<Unit>:
        +more : U32 <- H.Hvf.tcp_flush_act(vkey(conn), 0)
        vs_flusher.again(U32.is_ne(more, 0), blocked, mc, done, conn)
    case Fl.FClosed{}:
      do IO<Unit>:
        +more : U32 <- H.Hvf.tcp_flush_act(vkey(conn), 2)
        vs_flusher.again(U32.is_ne(more, 0), blocked, mc, done, conn)
    case Fl.FReset{quiet}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_flush_act(vkey(conn), 1)
        vs_flusher.reset(quiet, mc, done, conn)

@unsafe def vs_flusher.again(more: Bool, +blocked: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match more:
    case True{}:
      vs_flusher(mc, done, conn, blocked, 0)
    case False{}:
      IO.pure(Unit, Unit{})

@unsafe def vs_flusher.reset(quiet: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match quiet:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      vs_deliver(mc, done, V.VsEof{conn})

@unsafe def vs_flusher.saw(f: Maybe<&2, Fl.Facts>, +blocked: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match f:
    case None{}:
      IO.pure(Unit, Unit{})
    case Some{+facts}:
      vs_flusher.act(Fl.Flush.decide(facts, blocked, Lim.Lim.default()), blocked, mc, done, conn)

@unsafe def vs_flusher(+mc: Chan(M.Machine), +done: Chan(U32), +conn: U32, +blocked: Bool, park: U32) -> IO(Unit):
  do IO<Unit>:
    ws : +List<U32> <- H.Hvf.tcp_flush(vkey(conn), park)
    vs_flusher.saw(Fl.Flush.facts(ws), blocked, mc, done, conn)

@unsafe def vs_sent(flush: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match flush:
    case True{}:
      IO.spawn(Unit, vs_flusher(mc, done, conn, False{}, 0))
    case False{}:
      IO.pure(Unit, Unit{})

# The --vsock base path, kept by the C side (Hvf.vsock_base).
@unsafe def vsock_cmd(+mc: Chan(M.Machine), +done: Chan(U32), cmd: V.VsockCmd) -> IO(Unit):
  match cmd:
    case V.VsConnect{+conn, port}:
      do IO<Unit>:
        base : String <- H.Hvf.vsock_base()
        rc : U32 <- H.Hvf.unix_connect(vkey(conn), base ++ "_" ++ U32.show(port))
        vs_connect.go(U32.is_zero(rc), mc, done, conn)
    case V.VsSend{+conn, bs}:
      do IO<Unit>:
        rc : U32 <- H.Host.nat_send(vkey(conn), bs)
        vs_sent(U32.is_eq(rc, 1), mc, done, conn)
    case V.VsSendStaged{+conn, slot}:
      do IO<Unit>:
        rc : U32 <- H.Host.tcp_send_staged(vkey(conn), slot)
        vs_sent(U32.is_eq(rc, 1), mc, done, conn)
    case V.VsStageDrop{slot}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.stage_drop(slot)
        return Unit{}
    case V.VsRelease{conn}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_release(vkey(conn))
        return Unit{}
    case V.VsShutdown{conn}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.tcp_shutdown(vkey(conn))
        return Unit{}
    case V.VsClose{conn}:
      do IO<Unit>:
        _ : U32 <- H.Host.tcp_close(vkey(conn))
        return Unit{}
    case V.VsAccepted{+conn, port}:
      do IO<Unit>:
        rc : U32 <- H.Host.nat_send(vkey(conn), B.Bytes.of_string("OK " ++ U32.show(port) ++ "\n"))
        vs_sent(U32.is_eq(rc, 1), mc, done, conn)
        IO.spawn(Unit, vs_reader(mc, done, conn))

# Host clients asking for guest ports.
# The client asked for a guest port (src/vmm/clients.bend reads its line):
# filed as a connection, which the guest is offered; a bad line closes it.
@unsafe def vs_accept_loop.port(p: Maybe<&2, U32>, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match p:
    case None{}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.vsock_file(0)
        vs_accept_loop(mc, done)
    case Some{+port}:
      do IO<Unit>:
        +conn : U32 <- H.Hvf.vsock_file(1)
        vs_accept_loop.filed(U32.is_eq(conn, err()), mc, done, conn, port)

@unsafe def vs_accept_loop.filed(failed: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32, +port: U32) -> IO(Unit):
  match failed:
    case True{}:
      vs_accept_loop(mc, done)
    case False{}:
      do IO<Unit>:
        IO.spawn(Unit, vs_deliver(mc, done, V.VsIncoming{conn, port}))
        vs_accept_loop(mc, done)

@unsafe def vs_accept_loop.got(stop: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +ws: +List<U32>) -> IO(Unit):
  match stop:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      vs_accept_loop.port(Ck.Clients.connect_port(List.drop(&2, U32, ws, 1n)), mc, done)

@unsafe def vs_accept_loop(+mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    +ws : +List<U32> <- H.Hvf.vsock_accept(Ck.Clients.deadline_ms())
    vs_accept_loop.got(List.is_empty(&2, U32, ws), mc, done, ws)

# The display: Bend's Window shows the guest's framebuffer (host/hvf.c,
# Hvf.fb_present). The first frame goes through Window.frame (Bend's own
# renderer), the rest are blitted straight from guest memory. Keys go to the
# virtio keyboard (as Linux key codes, Km.Keymap.linux), the pointer and its
# buttons to the virtio tablet; closing the window stops the VM. The window
# is w x h points, one per framebuffer pixel.

def display.is_close(ev: Event) -> Bool:
  match ev:
    case Close{}:
      True{}
    case _:
      False{}

# Each window event as keyboard and tablet reports (src/dev/pointer.bend);
# closing the window stops the VM.
@unsafe def display.events(+mc: Chan(M.Machine), +done: Chan(U32), +w: U32, +h: U32, evs: List<Event>) -> IO(Bool):
  match evs:
    case Nil{}:
      IO.pure(Bool, False{})
    case Con{+ev, rest}:
      display.event(display.is_close(ev), mc, done, w, h, ev, rest)

@unsafe def display.event(close: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +w: U32, +h: U32, ev: Event, rest: List<Event>) -> IO(Bool):
  match close:
    case True{}:
      do IO<Bool>:
        _ : Result<&1, &1, U32, Unit> <- Chan.send(U32, done, 0)
        return True{}
    case False{}:
      do IO<Bool>:
        type_keys(mc, done, Ptr.Ptr.hids(ev, w, h))
        display.events(mc, done, w, h, rest)

@unsafe def display.loop(+mc: Chan(M.Machine), +done: Chan(U32), +w: U32, +h: U32, win: Window) -> IO(Unit):
  do IO<Unit>:
    r : Window & List<Event> <- H.Hvf.fb_present(win)
    display.next(mc, done, w, h, r)

@unsafe def display.next(+mc: Chan(M.Machine), +done: Chan(U32), +w: U32, +h: U32, r: Window & List<Event>) -> IO(Unit):
  match r:
    case (win, evs):
      do IO<Unit>:
        closed : Bool <- display.events(mc, done, w, h, evs)
        display.again(closed, mc, done, w, h, win)

@unsafe def display.again(closed: Bool, +mc: Chan(M.Machine), +done: Chan(U32), +w: U32, +h: U32, win: Window) -> IO(Unit):
  match closed:
    case True{}:
      Window.close(win)
    case False{}:
      do IO<Unit>:
        IO.sleep(16)
        display.loop(mc, done, w, h, win)

@unsafe def display.first(+mc: Chan(M.Machine), +done: Chan(U32), +w: U32, +h: U32, r: Window & Image & List<Event>) -> IO(Unit):
  match r:
    case (win, (img, evs)):
      display.loop(mc, done, w, h, win)

@unsafe def display.opened(+mc: Chan(M.Machine), +done: Chan(U32), +w: U32, +h: U32, r: Result<&1, &1, U32 & String, Window>) -> IO(Unit):
  match r:
    case Fail{(code, why)}:
      log_err("bend-vmm: no display window: " ++ why)
    case Done{win}:
      do IO<Unit>:
        first : Window & Image & List<Event> <- Window.frame(win, Pix{0})
        display.first(mc, done, w, h, first)

@unsafe def display.start(d: Maybe<&2, T.Display>, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match d:
    case None{}:
      IO.pure(Unit, Unit{})
    case Some{T.Display{+w, +h}}:
      do IO<Unit>:
        r : Result<&1, &1, U32 & String, Window> <- Window.open("bend-vmm", w, h)
        IO.spawn(Unit, display.opened(mc, done, w, h, r))

# Maps the framebuffer when --display asks for one.
def display.map(d: Maybe<&2, T.Display>) -> IO(Unit):
  match d:
    case None{}:
      IO.pure(Unit, Unit{})
    case Some{T.Display{w, h}}:
      do IO<Unit>:
        +rc : U32 <- H.Hvf.fb_init(w, h)
        die_if(U32.is_ne(rc, 0), "cannot map the framebuffer (" ++ U32.show(rc) ++ ")")

# Bytes typed on the host console go to the UART: this loop parks on stdin
# and hands each chunk to the machine. An idle guest may never exit (the GIC
# and timer live in Hypervisor.framework), so input cannot wait for exits.
# Pasted or piped input outruns the UART's 32-byte FIFO, so input_feed gives
# it what fits and the rest as the guest drains it, polling every 2 ms; after
# tries polls with no room (a guest not reading the UART) the rest goes
# anyway, and what does not fit is dropped as by the hardware.
@unsafe def input_feed(+mc: Chan(M.Machine), +done: Chan(U32), bs: +List<U32>, +tries: U32) -> IO(Unit):
  match bs:
    case Nil{}:
      IO.pure(Unit, Unit{})
    case Con{b, t}:
      +all = {b <> t : +List<U32>}
      do IO<Unit>:
        +m0 : M.Machine <- take(mc)
        +room : Nat = Bool.pick(Nat, U32.is_zero(tries), 4096n, M.Machine.uart_room(m0))
        m1 : M.Machine <- interp(Rt.Route.none(), mc, done, M.Machine, M.Machine.input(m0, List.take(&2, U32, all, room)))
        put(mc, m1)
        IO.sleep(Bool.pick(U32, List.is_empty(&2, U32, List.drop(&2, U32, all, room)), 0, 2))
        input_feed(mc, done, List.drop(&2, U32, all, room), Bool.pick(U32, Nat.is_eq(room, 0n), (tries - 1 : U32), 250))

# A console key (src/dev/escape.bend): bytes for the guest's UART, or an
# escape's action.
@unsafe def input_key(+mc: Chan(M.Machine), +done: Chan(U32), k: Es.Key) -> IO(Unit):
  match k:
    case Es.KBytes{bs}:
      input_feed(mc, done, bs, 250)
    case Es.KQuit{}:
      do IO<Unit>:
        log_err("\r\nbend-vmm: quit (Ctrl-A x)\r")
        IO.exit(0)
    case Es.KPause{}:
      do IO<Unit>:
        +st : +List<U32> <- H.Hvf.pause_state()
        escape.run(True{}, False{}, U32.is_ne(H.Host.first(st), 0), mc, done)
    case Es.KSnap{}:
      escape.run(False{}, True{}, False{}, mc, done)
    case Es.KHelp{}:
      escape.run(False{}, False{}, False{}, mc, done)

@unsafe def input_keys(+mc: Chan(M.Machine), +done: Chan(U32), ks: +List<Es.Key>) -> IO(Unit):
  match ks:
    case Nil{}:
      IO.pure(Unit, Unit{})
    case Con{k, rest}:
      do IO<Unit>:
        input_key(mc, done, k)
        input_keys(mc, done, rest)

@unsafe def input_loop.fed(+mc: Chan(M.Machine), +done: Chan(U32), r: Es.Esc & +List<Es.Key>) -> IO(Unit):
  match r:
    case (e, ks):
      do IO<Unit>:
        input_keys(mc, done, ks)
        input_loop(mc, done, e)

@unsafe def input_loop.go(eof: Bool, +mc: Chan(M.Machine), +done: Chan(U32), bs: +List<U32>, e: Es.Esc) -> IO(Unit):
  match eof:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      input_loop.fed(mc, done, Es.Esc.feed(bs, e))

@unsafe def input_loop(+mc: Chan(M.Machine), +done: Chan(U32), e: Es.Esc) -> IO(Unit):
  do IO<Unit>:
    +bs : +List<U32> <- H.Hvf.stdin_wait(64)
    input_loop.go(List.is_empty(&2, U32, bs), mc, done, bs, e)

# The console: a terminal's Ctrl-A keys act on the VMM; piped input all
# goes to the guest.
@unsafe def input_start(+mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    tty : U32 <- H.Hvf.stdin_tty()
    input_loop(mc, done, Es.Esc.new(U32.is_ne(tty, 0)))

# One vCPU: run, hand the exit to the machine, act on the answer, repeat.
@unsafe def vcpu_loop(+cpu: U32, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    e : V.RawExit <- H.Host.run(cpu)
    m : M.Machine <- take(mc)
    step : M.Step <- interp(cpu, mc, done, M.Step, M.Machine.on_exit(cpu, m, e))
    vcpu_loop.next(cpu, mc, done, step)

@unsafe def vcpu_loop.ctl(+cpu: U32, +mc: Chan(M.Machine), +done: Chan(U32), ctl: M.Control) -> IO(Unit):
  match ctl:
    case M.Run{}:
      vcpu_loop(cpu, mc, done)
    case M.Idle{}:
      # WFI: give the timer and the devices a moment, then resume.
      do IO<Unit>:
        IO.sleep(1)
        vcpu_loop(cpu, mc, done)
    case M.CpuStop{}:
      IO.pure(Unit, Unit{})
    case M.Stop{code}:
      do IO<Unit>:
        _ : Result<&1, &1, U32, Unit> <- Chan.send(U32, done, code)
        return Unit{}

@unsafe def vcpu_loop.next(+cpu: U32, +mc: Chan(M.Machine), +done: Chan(U32), step: M.Step) -> IO(Unit):
  match step:
    case M.Step{m, ctl}:
      do IO<Unit>:
        put(mc, m)
        vcpu_loop.ctl(cpu, mc, done, ctl)

# Devices, in slot order: virtio-rng, virtio-console (hvc0), virtio-net
# (the user-mode NAT), then a virtio-blk with --disk and a virtio-9p (tag
# "share") with --share.
def base_devices() -> +List<D.DevKind>:
  [D.RngKind{}, D.ConsoleKind{}, D.NetKind{[82, 84, 0, 18, 52, 86]}]

# One disk image: "path" (read-write) or "path:ro" (read-only).
def devices.kind(ro: Bool, +id: U32, sectors: U.U64) -> D.DevKind:
  match ro:
    case True{}:
      D.BlkRoKind{id, sectors}
    case False{}:
      D.BlkKind{id, sectors}

def bytes_str(bs: +List<U32>) -> String:
  match bs:
    case Nil{}:
      SNil{}
    case b <> t:
      SCon{Char.from_u32(b), bytes_str(t)}

# The directory part of a path ("." for none), and a path relative to it
# (an absolute one stays as it is).
def path_dir(+p: String) -> String:
  +parts = String.split(p, '/')
  Bool.pick(String, Nat.is_le(List.length(&2, String, parts), 1n), ".", String.join(List.take(&2, String, parts, Nat.sub(List.length(&2, String, parts), 1n)), "/"))

def path_under(+dir: String, +name: String) -> String:
  Bool.pick(String, String.starts_with(name, "/"), name, dir ++ "/" ++ name)

# The store an image at path (open as id) gives: a qcow2 image over its
# backing file's store (none when it names none), or a raw image. fuel
# bounds the chain.
@unsafe def devices.chain(fuel: Nat, +path: String, +id: U32) -> IO(St.Store):
  match fuel:
    case 0n:
      IO.die(St.Store, 1, "bend-vmm: a backing chain longer than 8 images")
    case 1n+f:
      do IO<St.Store>:
        die_if(U32.is_eq(id, err()), "cannot open the backing file " ++ path)
        +head : +List<U32> <- H.Host.disk_read(id, U.U64.zero(), 512)
        devices.chain.layer(Qc.Qcow.parse(head), f, path, id, head)

@unsafe def devices.chain.layer(m: Maybe<&2, Qc.Qcow>, f: Nat, +path: String, +id: U32, +head: +List<U32>) -> IO(St.Store):
  match m:
    case None{}:
      IO.pure(St.Store, St.RawStore{id})
    case Some{q}:
      do IO<St.Store>:
        below : St.Store <- devices.backing(f, path, id, Qc.Qcow.backing(head))
        return St.QcowStore{id, q, below}

# The store below a qcow2 image: its backing file (name at off, len bytes;
# relative to the image's directory), or none.
@unsafe def devices.backing(fuel: Nat, +path: String, +id: U32, b: U.U64 & U32) -> IO(St.Store):
  match b:
    case (off, +len):
      devices.backing.at(U32.is_zero(len), fuel, path, id, off, len)

@unsafe def devices.backing.at(none: Bool, fuel: Nat, +path: String, +id: U32, off: U.U64, +len: U32) -> IO(St.Store):
  match none:
    case True{}:
      IO.pure(St.Store, St.NoStore{})
    case False{}:
      do IO<St.Store>:
        name : +List<U32> <- H.Host.disk_read(id, off, len)
        +bpath : String = path_under(path_dir(path), bytes_str(name))
        bid : U32 <- H.Hvf.disk_open_with(bpath, Acc.Access.flags(Acc.Backing{}))
        devices.chain(fuel, bpath, bid)

# A disk image: qcow2 (its header says so) as a store over its backing
# chain, anything else raw.
@unsafe def devices.format(m: Maybe<&2, Qc.Qcow>, ro: Bool, +path: String, +id: U32, +head: +List<U32>) -> IO(D.DevKind):
  match m:
    case None{}:
      do IO<D.DevKind>:
        size : U.U64 <- H.Host.disk_size(id)
        return devices.kind(ro, id, U.U64.shr(9n, size))
    case Some{+q}:
      do IO<D.DevKind>:
        below : St.Store <- devices.backing(8n, path, id, Qc.Qcow.backing(head))
        return D.BlkStoreKind{St.QcowStore{id, q, below}, U.U64.shr(9n, Qc.Qcow.size(q)), ro}

@unsafe def devices.open(+ro: Bool, +path: String, +id: U32) -> IO(D.DevKind):
  do IO<D.DevKind>:
    die_if(U32.is_eq(id, err()), "cannot open a disk image")
    +head : +List<U32> <- H.Host.disk_read(id, U.U64.zero(), 512)
    +keep : Bool = Bool.not(ro) && Bool.not(Qc.Qcow.writable(head))
    Bool.pick(IO(Unit), keep, log_err("bend-vmm: " ++ path ++ " has internal snapshots (qemu-img snapshot -l): attached read-only"), IO.pure(Unit, Unit{}))
    devices.format(Qc.Qcow.parse(head), ro || keep, path, id, head)

# An image the host would not open for writing (src/disk/access.bend says
# which refusals) is attached read-only, and said so.
@unsafe def devices.retry(again: Bool, ro: Bool, +nc: Bool, +path: String, +id: U32) -> IO(D.DevKind):
  match again:
    case True{}:
      do IO<D.DevKind>:
        log_err("bend-vmm: " ++ path ++ " cannot be written: attached read-only")
        rid : U32 <- H.Hvf.disk_open_with(path, Acc.Access.flags_of(Acc.Reader{}, nc))
        devices.open(True{}, path, rid)
    case False{}:
      devices.open(ro, path, id)

# (src/disk/access.bend reads the entry: its path, :ro, :nocache)
@unsafe def devices.one(+spec: String) -> IO(D.DevKind):
  +ro = Acc.Access.spec_ro(spec)
  +nc = Acc.Access.spec_nocache(spec)
  +path : String = Acc.Access.spec_path(spec)
  do IO<D.DevKind>:
    +id : U32 <- H.Hvf.disk_open_with(path, Acc.Access.flags_of(Acc.Access.use(ro), nc))
    +e : U32 <- H.Hvf.disk_err()
    devices.retry(Bool.not(ro) && U32.is_eq(id, err()) && Acc.Access.fallback(e), ro, nc, path, id)

# --disk a.img,b.img:ro gives one virtio-blk per image, in order.
@unsafe def devices.disks(specs: List<&2, String>) -> IO(+List<D.DevKind>):
  match specs:
    case Nil{}:
      IO.pure(+List<D.DevKind>, [])
    case Con{spec, rest}:
      do IO<+List<D.DevKind>>:
        k : D.DevKind <- devices.one(spec)
        ks : +List<D.DevKind> <- devices.disks(rest)
        return k <> ks

@unsafe def devices.disk(none: Bool, disk: String) -> IO(+List<D.DevKind>):
  match none:
    case True{}:
      IO.pure(+List<D.DevKind>, [])
    case False{}:
      devices.disks(String.split(disk, ','))

# --share DIR[,quota=SIZE][,inodes=N][,tag=NAME][,ro], repeatable (src/vmm/cli.bend;
# Cli.check refused a malformed one): each share its own 9p device, by
# its tag; writes past a quota, and creates past an inode cap, fail
# (src/fs/quota.bend); a read-only
# share's number carries Ro.bit() (src/fs/readonly.bend), and the host
# refuses its changes too.
def devices.share.ro(ro: Bool, +sh: U32) -> IO(U32):
  match ro:
    case True{}:
      H.Hvf.share_ro(sh)
    case False{}:
      IO.pure(U32, 0)

def devices.share.with(+dir: String, q: U.U64, +tag: String, +ro: Bool, +meta: Bool, +inodes: U32) -> IO(D.DevKind):
  match q:
    case U.U64{qh, ql}:
      do IO<D.DevKind>:
        +sh : U32 <- H.Hvf.share_open(dir)
        die_if(U32.is_eq(sh, err()), "cannot open the shared directory " ++ dir)
        _ : U32 <- H.Hvf.share_quota(sh, qh, ql)
        _ : U32 <- H.Hvf.share_inodes(sh, inodes)
        _ : U32 <- devices.share.ro(ro, sh)
        return D.P9Kind{(Ro.Ro.mark(sh, ro) .|. Bool.pick(U32, meta, Mt.Meta.bit_meta(), 0) : U32), tag}

def devices.share.one(o: Cli.ShareOpt) -> IO(D.DevKind):
  match o:
    case Cli.ShareOpt{dir, q, tag, ro, meta}:
      devices.share.with(dir, q, tag, ro, meta, 0)
    case Cli.ShareOptN{dir, q, tag, ro, meta, n}:
      devices.share.with(dir, q, tag, ro, meta, n)

def devices.share.go(os: List<&2, Cli.ShareOpt>) -> IO(+List<D.DevKind>):
  match os:
    case Nil{}:
      IO.pure(+List<D.DevKind>, [])
    case Con{o, rest}:
      do IO<+List<D.DevKind>>:
        k : D.DevKind <- devices.share.one(o)
        ks : +List<D.DevKind> <- devices.share.go(rest)
        return Con{k, ks}

def devices.share(none: Bool, +spec: String) -> IO(+List<D.DevKind>):
  match none:
    case True{}:
      IO.pure(+List<D.DevKind>, [])
    case False{}:
      devices.share.go(Cli.Cli.shares(spec))

# --vsock PATH: a virtio-vsock device (guest CID 3) whose host side is
# Unix sockets under PATH.
def devices.vsock(none: Bool, +path: String) -> IO(+List<D.DevKind>):
  match none:
    case True{}:
      IO.pure(+List<D.DevKind>, [])
    case False{}:
      do IO<+List<D.DevKind>>:
        +why : String <- H.Host.listen.ok(path)
        die_if(Bool.not(String.is_empty(why)), "cannot listen on the vsock socket " ++ path ++ ": " ++ why)
        +rc : U32 <- H.Hvf.vsock_listen(path, Hf.Files.private(), Ck.Clients.backlog_vsock())
        die_if(U32.is_ne(rc, 0), "cannot listen on the vsock socket (" ++ U32.show(rc) ++ ")")
        return [D.VsockKind{U.U64{0, 3}}]

# A virtio keyboard, always (the power button), and with --display a tablet
# for the window.
def devices.input(none: Bool) -> +List<D.DevKind>:
  match none:
    case True{}:
      [D.InputKind{False{}}]
    case False{}:
      [D.InputKind{False{}}, D.InputKind{True{}}]

# --lan: the LAN NIC (src/vmm/cli.bend reads the spec; Cli.check refused a
# malformed one), its socket bound in the LAN directory.
@unsafe def devices.lan.go(spec: Maybe<&2, Cli.LanSpec>) -> IO(+List<D.DevKind>):
  match spec:
    case None{}:
      IO.pure(+List<D.DevKind>, [])
    case Some{Cli.LanSpec{+dir, +mac, ip, prefix}}:
      do IO<+List<D.DevKind>>:
        +rc : U32 <- H.Host.lan_open(dir, mac)
        die_if(U32.is_ne(rc, 0), "cannot join the LAN in " ++ dir ++ " (" ++ U32.show(rc) ++ "; it must be this user's directory, mode 0700, and this MAC's socket not in use)")
        return [D.LanKind{mac, ip, prefix}]

@unsafe def devices.lan(none: Bool, spec: String) -> IO(+List<D.DevKind>):
  match none:
    case True{}:
      IO.pure(+List<D.DevKind>, [])
    case False{}:
      devices.lan.go(Cli.Cli.lan(spec))

# The balloon (on unless --balloon off; a restore has it when its snapshot
# has it): it goes last, so the other devices keep their slots.
# (pct: --balloon auto,max=PCT; 0 or 50 is the default cap, half the RAM)
def devices.balloon(on: Bool, +auto: Bool, +pct: U32) -> +List<D.DevKind>:
  match on:
    case True{}:
      Bool.pick(+List<D.DevKind>, U32.is_zero(pct) || U32.is_eq(pct, 50), [D.BalloonKind{auto}], [D.BalloonMaxKind{pct}])
    case False{}:
      []

# --pack NAME: a pack, empty at boot (src/disk/pack.bend); none without it.
def devices.pack(+name: String) -> +List<D.DevKind>:
  Bool.pick(+List<D.DevKind>, String.is_empty(name), [], [D.PackKind{Pk.Pack.new(name)}])

# A restored machine's pack: the snapshot's, its table included.
def pack_kinds(ks: +List<D.DevKind>) -> +List<D.DevKind>:
  match ks:
    case Nil{}:
      []
    case D.PackKind{pk} <> t:
      D.PackKind{pk} <> pack_kinds(t)
    case k <> t:
      pack_kinds(t)

# The devices: the pack (packs: none or one) after the disks.
@unsafe def devices(o: Op.Opts, +balloon: Bool, +auto: Bool, +pct: U32, +packs: +List<D.DevKind>) -> IO(+List<D.DevKind>):
  match o:
    case Op.Opts{k, i, p, c, m, n, +d, +sh, rs, ct, +vk, dp, fw, nv, fd, +ln}:
      do IO<+List<D.DevKind>>:
        +lan : +List<D.DevKind> <- devices.lan(String.is_empty(ln), ln)
        +disks : +List<D.DevKind> <- devices.disk(String.is_empty(d), d)
        +shares : +List<D.DevKind> <- devices.share(String.is_empty(sh), sh)
        +socks : +List<D.DevKind> <- devices.vsock(String.is_empty(vk), vk)
        +bl : +List<D.DevKind> = devices.balloon(balloon, auto, pct)
        return List.append(&2, D.DevKind, base_devices(), List.append(&2, D.DevKind, lan, List.append(&2, D.DevKind, List.append(&2, D.DevKind, disks, packs), List.append(&2, D.DevKind, shares, List.append(&2, D.DevKind, socks, List.append(&2, D.DevKind, devices.input(String.is_empty(dp)), bl))))))

def initrd_of(present: Bool, start: U.U64, end: U.U64) -> Maybe<&2, T.Initrd>:
  match present:
    case True{}:
      Some{T.Initrd{start, end}}
    case False{}:
      None{}

def place_initrd(present: Bool, path: String, at: U.U64) -> IO(U32):
  match present:
    case True{}:
      H.Host.load_raw(path, at)
    case False{}:
      IO.pure(U32, 0)

def no_image() -> I.ImageInfo:
  I.ImageInfo{U.U64.zero(), U.U64.zero(), U.U64.zero()}

# The value of a flag that src/vmm/opts.bend doesn't keep.
def flag_of(flag: String) -> IO(String):
  do IO<String>:
    args : List<String> <- H.Hvf.args()
    +prog : U32 <- H.Hvf.prog()
    return Cli.Cli.find(List.drop(&1, String, args, U32.to_nat(prog)), flag)

# --pmem: maps the file past RAM. Its size in 2 MiB units, 0 without one.
def map_pmem(at: U.U64) -> IO(U32):
  match at:
    case U.U64{hi, lo}:
      do IO<U32>:
        +path : String <- flag_of("--pmem")
        +units : U32 <- H.Hvf.pmem(path, hi, lo)
        die_if(Bool.not(String.is_empty(path)) && U32.is_zero(units), "cannot map " ++ path ++ " (--pmem takes a file of whole 2 MiB, up to 16 GiB)")
        return units

# Writes the DTB and the initrd where the layout says; answers (entry, dtb).
def boot_linux.lay(lay: I.Layout, o: Op.Opts, +ilen: U32, nslots: Nat) -> IO(U.U64 & U.U64):
  match lay o:
    case I.Layout{kernel, kend, +dtb, +rd, rd_end} Op.Opts{k, initrd, p, cmdline, +mem, cpus, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
      +has_rd = U32.is_ne(ilen, 0)
      do IO<U.U64 & U.U64>:
        cfg : T.DtbCfg = T.DtbCfg{U32.to_nat(cpus), ram_bytes(mem), cmdline, initrd_of(has_rd, rd, rd_end), nslots, display_of(dp), False{}}
        +pmem : U.U64 = L.Layout.pmem_base(mem)
        units : U32 <- map_pmem(pmem)
        rc : U32 <- H.Host.write(dtb, T.Dtb.build_pmem(cfg, pmem, units))
        die_if(U32.is_ne(rc, 0), "writing the DTB")
        got : U32 <- place_initrd(has_rd, initrd, rd)
        die_if(U32.is_ne(got, ilen), "loading the initrd")
        return (kernel, dtb)

def boot_linux.placed(placed: Maybe<&2, I.Layout>, o: Op.Opts, ilen: U32, nslots: Nat) -> IO(U.U64 & U.U64):
  match placed:
    case None{}:
      IO.die(U.U64 & U.U64, 1, "bend-vmm: the kernel, DTB and initrd do not fit in RAM")
    case Some{lay}:
      boot_linux.lay(lay, o, ilen, nslots)

# Loads the kernel at the start of RAM (text_offset 0, every kernel since
# 3.17), then places the DTB and initrd after it.
def boot_linux(+o: Op.Opts, nslots: Nat) -> IO(U.U64 & U.U64):
  match o:
    case Op.Opts{kernel, +initrd, p, c, +mem, cpus, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
      do IO<U.U64 & U.U64>:
        +klen : U32 <- H.Host.load(kernel, ram())
        die_if(U32.is_eq(klen, err()), "cannot load the kernel")
        hdr : +List<U32> <- H.Host.read(ram(), 64)
        +rlen : U32 <- H.Hvf.file_size(initrd)
        +ilen : U32 = Bool.pick(U32, U32.is_eq(rlen, err()), 0, rlen)
        info : I.ImageInfo = Maybe.default(&2, I.ImageInfo, I.Image.parse(hdr), no_image())
        placed : Maybe<&2, I.Layout> = I.Image.layout(ram(), ram_bytes(mem), info, klen, 65536, ilen)
        boot_linux.placed(placed, o, ilen, nslots)

# A bare-metal payload runs from the start of RAM, with the DTB 64 MiB in.
def boot_payload(+o: Op.Opts, nslots: Nat) -> IO(U.U64 & U.U64):
  match o:
    case Op.Opts{k, i, payload, cmdline, +mem, cpus, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
      +dtb = U.U64.add_u32(ram(), 67108864)
      do IO<U.U64 & U.U64>:
        cfg : T.DtbCfg = T.DtbCfg{U32.to_nat(cpus), ram_bytes(mem), cmdline, None{}, nslots, display_of(dp), False{}}
        n : U32 <- H.Host.load(payload, ram())
        die_if(U32.is_eq(n, err()), "cannot load the payload")
        _ : U32 <- H.Host.write(dtb, T.Dtb.build(cfg))
        return (ram(), dtb)

# --firmware: UEFI firmware runs in place from flash bank 0 (address 0) and
# finds the device tree, with the flash banks in it, at the start of RAM, as
# edk2's ArmVirtQemu expects of QEMU's virt machine.
def boot_uefi(+o: Op.Opts, nslots: Nat) -> IO(U.U64 & U.U64):
  match o:
    case Op.Opts{k, i, p, cmdline, +mem, cpus, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
      do IO<U.U64 & U.U64>:
        +csz : U32 <- H.Hvf.file_size(fw)
        die_if(Bool.not(L.Layout.flash_fits(csz)), "the firmware " ++ fw ++ " is missing or larger than its 64 MiB flash bank")
        +vsz : U32 <- H.Hvf.file_size(nv)
        die_if(Bool.not(String.is_empty(nv)) && Bool.not(L.Layout.flash_fits(vsz)), "the variable store " ++ nv ++ " is missing or larger than its 64 MiB flash bank")
        +rc : U32 <- H.Hvf.fw_load(fw, nv)
        die_if(U32.is_ne(rc, 0), "cannot load the firmware (step " ++ U32.show(rc) ++ ")")
        cfg : T.DtbCfg = T.DtbCfg{U32.to_nat(cpus), ram_bytes(mem), cmdline, None{}, nslots, display_of(dp), True{}}
        _ : U32 <- H.Host.write(ram(), T.Dtb.build(cfg))
        return (L.Layout.flash0_base(), ram())

def boot.kernel(payload: Bool, o: Op.Opts, nslots: Nat) -> IO(U.U64 & U.U64):
  match payload:
    case True{}:
      boot_payload(o, nslots)
    case False{}:
      boot_linux(o, nslots)

def boot.go(kernel: Bool, +o: Op.Opts, nslots: Nat) -> IO(U.U64 & U.U64):
  match kernel:
    case False{}:
      boot_uefi(o, nslots)
    case True{}:
      boot.kernel(String.is_empty(Op.Opts.kernel(o)), o, nslots)

def boot(+o: Op.Opts, nslots: Nat) -> IO(U.U64 & U.U64):
  boot.go(String.is_empty(Op.Opts.firmware(o)), o, nslots)

# Stop code 1 is a guest reset: start over in a fresh process.
def stopped.reset(reset: Bool, +code: U32) -> IO(Unit):
  match reset:
    case True{}:
      do IO<Unit>:
        log_err("bend-vmm: reset")
        _ : U32 <- H.Hvf.reexec()
        IO.die(Unit, 1, "bend-vmm: cannot restart")
    case False{}:
      do IO<Unit>:
        log_err("bend-vmm: stopped (" ++ U32.show(code) ++ ")")
        IO.exit(code)

def stopped(+code: U32) -> IO(Unit):
  stopped.reset(U32.is_eq(code, 1), code)

# Starts the control socket when --control names one.
@unsafe def control(none: Bool, +path: String, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match none:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      do IO<Unit>:
        +why : String <- H.Host.listen.ok(path)
        die_if(Bool.not(String.is_empty(why)), "cannot listen on the control socket " ++ path ++ ": " ++ why)
        +rc : U32 <- H.Hvf.ctl_listen(path, Hf.Files.private(), Ck.Clients.backlog_control())
        die_if(U32.is_ne(rc, 0), "cannot listen on the control socket (" ++ U32.show(rc) ++ ")")
        IO.spawn(Unit, ctl_loop(mc, done))

# Port forwarding
# ===============
#
# --forward [ADDR:]HOSTPORT:GUESTPORT[,...]: the host listens on ADDR
# (127.0.0.1 when not given) port HOSTPORT, and each client becomes a NAT
# connection to the guest's GUESTPORT (V.TcpIncoming): the NAT sends the
# guest a SYN from 10.0.2.2, and the host reads the client's socket once the
# guest accepts (V.TcpAccepted).

# A forwarded client's SYN timer: every 2 s, while the guest has not
# answered the NAT's SYN, the NAT is told (it sends the SYN again, and gives
# up on the third time).
@unsafe def fwd_timer(n: Nat, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match n:
    case 0n:
      IO.pure(Unit, Unit{})
    case 1n+p:
      do IO<Unit>:
        IO.sleep(2000)
        +m : M.Machine <- take(mc)
        put(mc, m)
        fwd_timer.go(Nt.Slirp.syn_pending(net_slirp(m), conn), p, mc, done, conn)

@unsafe def fwd_timer.go(pending: Bool, n: Nat, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match pending:
    case True{}:
      do IO<Unit>:
        net_deliver(mc, done, V.TcpSynTimeout{conn})
        fwd_timer(n, mc, done, conn)
    case False{}:
      IO.pure(Unit, Unit{})

@unsafe def fwd_client(+mc: Chan(M.Machine), +done: Chan(U32), +conn: U32, gport: U32) -> IO(Unit):
  do IO<Unit>:
    net_deliver(mc, done, V.TcpIncoming{conn, gport})
    fwd_timer(3n, mc, done, conn)

@unsafe def fwd_loop.got(stop: Bool, +idx: U32, +gport: U32, +mc: Chan(M.Machine), +done: Chan(U32), +conn: U32) -> IO(Unit):
  match stop:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      do IO<Unit>:
        IO.spawn(Unit, fwd_client(mc, done, conn, gport))
        fwd_loop(idx, gport, mc, done)

# Forward idx's clients, for guest port gport.
@unsafe def fwd_loop(+idx: U32, +gport: U32, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    +conn : U32 <- H.Hvf.fwd_accept(idx)
    fwd_loop.got(U32.is_eq(conn, err()), idx, gport, mc, done, conn)

@unsafe def forwards.listened(+rc: U32, +idx: U32, +addr: String, +hport: U32, +gport: U32, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    why : String <- H.Hvf.err_text(rc)
    die_if(U32.is_ne(rc, 0), "--forward: cannot listen on " ++ addr ++ ":" ++ U32.show(hport) ++ ": " ++ why)
    IO.spawn(Unit, fwd_loop(idx, gport, mc, done))

@unsafe def forwards.one(m: Maybe<&2, Cli.Fwd>, +idx: U32, spec: String, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match m:
    case None{}:
      IO.die(Unit, 1, "bend-vmm: --forward " ++ spec ++ ": want [ADDR:]HOSTPORT:GUESTPORT (an IPv4 address, ports 1 to 65535)")
    case Some{Cli.Fwd{+addr, +hport, +gport}}:
      do IO<Unit>:
        die_if(U32.is_le(Cli.Fwd.max(), idx), "--forward: at most " ++ U32.show(Cli.Fwd.max()) ++ " forwards")
        +rc : U32 <- H.Hvf.fwd_listen(idx, addr, hport, Ck.Clients.backlog_forward())
        forwards.listened(rc, idx, addr, hport, gport, mc, done)

# Listens for every forward (one that cannot listen, its port taken or its
# address not the host's, stops the VMM) and accepts their clients.
@unsafe def forwards(+idx: U32, specs: List<&2, String>, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match specs:
    case Nil{}:
      IO.pure(Unit, Unit{})
    case Con{+spec, rest}:
      do IO<Unit>:
        forwards.one(Cli.Fwd.parse(spec), idx, spec, mc, done)
        forwards((idx + 1 : U32), rest, mc, done)

# SIGTERM and SIGHUP press the guest's power button and give it
# shutdown_ms to power off; SIGINT, a second signal, or the time running
# out stop the VMM at once (exit status 128 + the signal).
def shutdown_ms() -> U32:
  10000

@unsafe def signals.late(+sig: U32, +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    IO.sleep(shutdown_ms())
    log_err("bend-vmm: the guest did not power off in time")
    _ : Result<&1, &1, U32, Unit> <- Chan.send(U32, done, (128 + sig : U32))
    return Unit{}

@unsafe def signals.got(soft: Bool, +sig: U32, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match soft:
    case True{}:
      do IO<Unit>:
        log_err("bend-vmm: signal " ++ U32.show(sig) ++ ": pressing the power button")
        power_button(mc, done)
        IO.spawn(Unit, signals.late(sig, done))
        signals(False{}, mc, done)
    case False{}:
      do IO<Unit>:
        _ : Result<&1, &1, U32, Unit> <- Chan.send(U32, done, (128 + sig : U32))
        return Unit{}

@unsafe def signals.on(fail: Bool, first: Bool, +sig: U32, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match fail:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      # SIGINT is 2
      signals.got(Bool.and(first, U32.is_ne(sig, 2)), sig, mc, done)

@unsafe def signals(first: Bool, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    +sig : U32 <- H.Hvf.signal_wait()
    signals.on(U32.is_eq(sig, err()), first, sig, mc, done)

# The clock (src/virtio/balauto.bend): every Auto.period_ms() the host
# settles the guest RAM it wrote (H.Hvf.ram_settle), and once
# Auto.start_ms() passed, an automatic balloon's driver is asked for fresh
# statistics (M.Machine.balloon_poll), which move the balloon's target.
# Auto.ticks says when it ends: at once on a machine without the automatic
# balloon where nothing needs settling.
@unsafe def balloon_poll.tick(polls: Bool, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match polls:
    case False{}:
      IO.pure(Unit, Unit{})
    case True{}:
      do IO<Unit>:
        +m0 : M.Machine <- take(mc)
        +m1 : M.Machine <- interp(Rt.Route.none(), mc, done, M.Machine, M.Machine.balloon_poll(m0))
        put(mc, m1)

@unsafe def balloon_poll.on(go: Bool, +auto: Bool, +elapsed: U32, +mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  match go:
    case False{}:
      IO.pure(Unit, Unit{})
    case True{}:
      do IO<Unit>:
        IO.sleep(Au.Auto.period_ms())
        +settled : U32 <- H.Hvf.ram_settle()
        +now : U32 = Au.Auto.later(elapsed)
        balloon_poll.tick(Au.Auto.polls(auto, now), mc, done)
        balloon_poll.on(Au.Auto.ticks(auto, settled), auto, now, mc, done)

@unsafe def balloon_poll(+mc: Chan(M.Machine), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    +m0 : M.Machine <- take(mc)
    +on : Bool = M.Machine.auto_balloon(m0)
    put(mc, m0)
    balloon_poll.on(True{}, on, 0, mc, done)

# Runs a machine: the vCPU loops of the given CPUs, console input and the
# control socket; ends when a vCPU stops the VM.
@unsafe def run_machine(+mc: Chan(M.Machine), +done: Chan(U32), +ctl: String, disp: String, fwd: String, cpus: +List<U32>) -> IO(Unit):
  do IO<Unit>:
    resolver()
    forwards(0, Cli.Fwd.specs(fwd), mc, done)
    spawn_cpus(mc, done, cpus)
    display.start(display_window(disp), mc, done)
    IO.spawn(Unit, input_start(mc, done))
    IO.spawn(Unit, signals(True{}, mc, done))
    IO.spawn(Unit, vs_accept_loop(mc, done))
    IO.spawn(Unit, lan_loop(mc, done))
    IO.spawn(Unit, balloon_poll(mc, done))
    control(String.is_empty(ctl), ctl, mc, done)
    got : Maybe<&1, U32> <- Chan.recv(U32, done)
    +code : U32 = Maybe.default(&1, U32, got, 2)
    stopped(code)

@unsafe def spawn_cpus(+mc: Chan(M.Machine), +done: Chan(U32), cpus: +List<U32>) -> IO(Unit):
  match cpus:
    case Nil{}:
      IO.pure(Unit, Unit{})
    case Con{c, rest}:
      do IO<Unit>:
        IO.spawn(Unit, vcpu_loop(c, mc, done))
        spawn_cpus(mc, done, rest)

@unsafe def start.go(cpus: U32, ctl: String, disp: String, fwd: String, kinds: +List<D.DevKind>, pc: U.U64, dtb: U.U64) -> IO(Unit):
  do IO<Unit>:
    rc : U32 <- H.Host.vcpu_create(0)
    die_if(U32.is_ne(rc, 0), "cannot create vCPU 0")
    boot_regs(0, pc, dtb)
    +mc : Chan(M.Machine) <- Chan.new(M.Machine, 1)
    put(mc, M.Machine.new(U32.to_nat(cpus), kinds))
    +done : Chan(U32) <- Chan.new(U32, 4)
    run_machine(mc, done, ctl, disp, fwd, [0])

@unsafe def start(o: Op.Opts, kinds: +List<D.DevKind>, entry: U.U64 & U.U64) -> IO(Unit):
  match o:
    case Op.Opts{k, i, p, c, m, cpus, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
      match entry:
        case (pc, dtb):
          start.go(cpus, ct, dp, fd, kinds, pc, dtb)

# Restore
# =======
#
# --restore FILE: the VMM starts with the options the snapshot was taken with
# (its devices must be reachable at the same paths), maps guest RAM from the
# file, decodes the machine, creates every vCPU the snapshot saved (their
# registers come back as they are created), restores the GIC, and runs the
# vCPUs that PSCI had on. Host sockets are gone, so the NAT starts empty.

def forget_lan(ds: +List<D.Dev>) -> +List<D.Dev>:
  match ds:
    case Nil{}:
      []
    case Con{d, rest}:
      D.Dev.forget_lan(d) <> forget_lan(rest)

# After a restore the host holds nothing: the NAT's connections and the LAN
# frame it held are gone.
def forget_net(m: M.Machine) -> M.Machine:
  match m:
    case M.Machine{ps, u, ui, ds, ls, r, ri, n, fl}:
      M.Machine{ps, u, ui, forget_lan(ds), ls, r, ri, Nt.Slirp.new(), fl}

def psci_on(m: M.Machine) -> +List<Bool>:
  match m:
    case M.Machine{Ps.PsciState{on}, u, ui, ds, ls, r, ri, n, fl}:
      on

# CPU indexes i (from i0) whose saved flag is set, created now; answers the
# ones PSCI has on.
@unsafe def restore_cpus(i: U32, saved: +List<U32>, +on: +List<Bool>) -> IO(+List<U32>):
  match saved:
    case Nil{}:
      IO.pure(+List<U32>, [])
    case Con{+flag, rest}:
      +i = i
      +now_on = Maybe.default(&2, Bool, List.head(&2, Bool, on), False{}) && U32.is_ne(flag, 0)
      do IO<+List<U32>>:
        _ : U32 <- restore_cpu(U32.is_ne(flag, 0), i)
        +more : +List<U32> <- restore_cpus((i + 1 : U32), rest, List.drop(&2, Bool, on, 1n))
        return Bool.pick(+List<U32>, now_on, i <> more, more)

@unsafe def restore_cpu(saved: Bool, i: U32) -> IO(U32):
  match saved:
    case True{}:
      H.Host.vcpu_create(i)
    case False{}:
      IO.pure(U32, 0)

@unsafe def restore.machine(got: Maybe<&2, M.Machine>, +o: Op.Opts, kinds: +List<D.DevKind>) -> IO(Unit):
  match got:
    case None{}:
      IO.die(Unit, 1, "bend-vmm: the snapshot's machine state does not decode")
    case Some{m}:
      do IO<Unit>:
        +info : +List<U32> <- H.Hvf.snap_info()
        +m2 : M.Machine = forget_net(m)
        cpus : +List<U32> <- restore_cpus(0, List.drop(&2, U32, info, 2n), psci_on(m2))
        gic : U32 <- H.Hvf.snap_gic()
        die_if(U32.is_ne(gic, 0), "cannot restore the GIC state")
        +mc : Chan(M.Machine) <- Chan.new(M.Machine, 1)
        put(mc, m2)
        +done : Chan(U32) <- Chan.new(U32, 4)
        log_err("bend-vmm: restored")
        run_machine(mc, done, Op.Opts.control(o), Op.Opts.display(o), Op.Opts.forward(o), cpus)

# A UEFI guest's flash banks come back from the same firmware and variable
# files; bank 1 stays unmapped when the snapshot caught a flash command.
def restore.flash(none: Bool, +o: Op.Opts) -> IO(Unit):
  match none:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      match o:
        case Op.Opts{k, i, p, c, m, n, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
          do IO<Unit>:
            +rc : U32 <- H.Hvf.fw_load(fw, nv)
            die_if(U32.is_ne(rc, 0), "cannot load the firmware (step " ++ U32.show(rc) ++ ")")

def restore.flash_mode(m: Maybe<&2, M.Machine>) -> IO(U32):
  match m:
    case None{}:
      IO.pure(U32, 0)
    case Some{mc}:
      H.Hvf.flash(3, Bool.to_u32(U32.is_zero(Pf.Pflash.mode(M.Machine.flash_of(mc)))), 0, [])

# The devices of a machine, as their snapshot words (Snap's Enc.kind).
def kinds_words(ks: +List<D.DevKind>) -> +List<U32>:
  match ks:
    case Nil{}:
      []
    case Con{k, rest}:
      List.append(&2, U32, Snap.Enc.kind(k), kinds_words(rest))

def devs_kinds(ds: +List<D.Dev>) -> +List<D.DevKind>:
  match ds:
    case Nil{}:
      []
    case Con{D.Dev{k, mm, qs, st}, rest}:
      k <> devs_kinds(rest)

def has_balloon(ks: +List<D.DevKind>) -> Bool:
  match ks:
    case Nil{}:
      False{}
    case Con{k, rest}:
      D.Dev.is_balloon(k) || has_balloon(rest)

def has_auto_balloon(ks: +List<D.DevKind>) -> Bool:
  match ks:
    case Nil{}:
      False{}
    case Con{k, rest}:
      D.Dev.auto_kind(k) || has_auto_balloon(rest)

# The automatic balloon's cap in a snapshot's devices (50: the default).
def balloon_pct(ks: +List<D.DevKind>) -> U32:
  match ks:
    case Nil{}:
      50
    case Con{+k, rest}:
      Bool.pick(U32, D.Dev.is_balloon(k), D.Dev.pct_of(k), balloon_pct(rest))

def machine_kinds(m: Maybe<&2, M.Machine>) -> +List<D.DevKind>:
  match m:
    case None{}:
      []
    case Some{M.Machine{ps, u, ui, devs, irqs, rtc, ri, net, fl}}:
      devs_kinds(devs)

def words_eq(a: +List<U32>, b: +List<U32>) -> Bool:
  match a b:
    case Nil{} Nil{}:
      True{}
    case Con{x, xs} Con{y, ys}:
      U32.is_eq(x, y) && words_eq(xs, ys)
    case _ _:
      False{}

# Reading a snapshot's layout (src/vmm/snapfile.bend): the header, then
# each length prefix where Snapf.need says, then the parts the layout names.
def snap.bad() -> IO(Sf.Layout):
  IO.die(Sf.Layout, 1, "bend-vmm: cannot read the snapshot (22)")

def snap.load(fits: Bool, +l: Sf.Layout) -> IO(Sf.Layout):
  match fits:
    case False{}:
      snap.bad()
    case True{}:
      do IO<Sf.Layout>:
        +rc : U32 <- H.Hvf.snap_load(Sf.Snapf.load.wire(l))
        die_if(U32.is_ne(rc, 0), "cannot read the snapshot (" ++ U32.show(rc) ++ ")")
        return l

# The next step once a length prefix is read: a short read is a bad file.
def snap.next(full: Bool, +h: Sf.Head, +lens: +List<U.U64>) -> Sf.Need:
  match full:
    case False{}:
      Sf.NBad{}
    case True{}:
      Sf.Snapf.need(h, lens)

# fuel: the header's length prefixes (words, GIC, at most 64 vCPUs) and one
# more step. One def, recursing on fuel only: no @unsafe, no forward calls.
def snap.walk(fuel: Nat, need: Sf.Need, +h: Sf.Head, +lens: +List<U.U64>, +size: U.U64) -> IO(Sf.Layout):
  match fuel:
    case 0n:
      snap.bad()
    case 1n+p:
      match need:
        case Sf.NBad{}:
          snap.bad()
        case Sf.NDone{+l}:
          snap.load(Sf.Snapf.fits(l, size), l)
        case Sf.NRead{U.U64{hi, lo}}:
          do IO<Sf.Layout>:
            +b : +List<U32> <- H.Hvf.snap_peek(hi, lo, 8)
            +more : +List<U.U64> = List.append(&2, U.U64, lens, [B.Bytes.read_le64(b)])
            snap.walk(p, snap.next(U32.is_eq(U32.from_nat(List.length(&2, U32, b)), 8), h, more), h, more, size)

def snap.start(h: Maybe<&2, Sf.Head>, +size: U.U64) -> IO(Sf.Layout):
  match h:
    case None{}:
      snap.bad()
    case Some{+h}:
      snap.walk(67n, Sf.Snapf.need(h, []), h, [], size)

@unsafe def restore(+path: String, +now: Op.Opts) -> IO(Unit):
  do IO<Unit>:
    +st : +List<U32> <- H.Hvf.snap_open(path)
    die_if(U32.is_ne(H.Host.first(st), 0), "cannot read the snapshot (" ++ U32.show(H.Host.first(st)) ++ ")")
    hb : +List<U32> <- H.Hvf.snap_peek(0, 0, 40)
    +l : Sf.Layout <- snap.start(Sf.Snapf.head(Sf.Snapf.version(Sf.Snapf.word(st, 1n)), hb), Sf.Snapf.u64_at(st, 2n))
    saved : List<String> <- H.Hvf.snap_args()
    +prog : U32 <- H.Hvf.prog()
    +o0 : Op.Opts = Op.Restore.opts(List.drop(&1, String, saved, Nat.sub(U32.to_nat(prog), 1n)), now)
    +o : Op.Opts = Op.Opts.with_size(o0, Sf.Snapf.mem_mib(l), Sf.Snapf.cpus(l, Op.Opts.cpus(o0)))
    die_if(Bool.not(Sf.Snapf.agrees(l, ram())), "the snapshot's header does not describe a machine this host makes")
    +why : String = Op.Restore.differs(o, now)
    die_if(Bool.not(String.is_empty(why)), why)
    # the disks as they were when it was taken, from its copies
    # (src/vmm/disksnap.bend; none when it has none)
    tagged : List<String> <- H.Hvf.snap_args()
    +back : U32 <- dsnap.run(Ds.Dsnap.restore(path, Ds.Dsnap.gen_of(tagged), Ds.Dsnap.writable(Op.Opts.disk(o))), 0)
    die_if(U32.is_ne(back, 0), "cannot set the disks back from the snapshot's copies (" ++ U32.show(back) ++ "): are " ++ path ++ ".*.disk* there?")
    +vm : U32 <- H.Host.vm_init(Op.Opts.mem(o), L.Layout.gicd_base(), L.Layout.gicr_base(), ram(), Op.Opts.cpus(o))
    die_if(U32.is_ne(vm, 0), "cannot create the VM (step " ++ U32.show(vm) ++ ")")
    display.map(display_of(Op.Opts.display(o)))
    restore.flash(String.is_empty(Op.Opts.firmware(o)), o)
    ws : +List<U32> <- H.Hvf.snap_machine()
    +got : Maybe<&2, M.Machine> = Snap.Snap.decode(ws)
    # the balloon as the snapshot has it (snapshots from before it was the
    # default have none)
    +kinds : +List<D.DevKind> <- devices(o, has_balloon(machine_kinds(got)), has_auto_balloon(machine_kinds(got)), balloon_pct(machine_kinds(got)), pack_kinds(machine_kinds(got)))
    # the devices as this run opened them (a disk's size, read-only, its
    # format) must be the snapshot's
    die_if(Bool.not(words_eq(kinds_words(machine_kinds(got)), kinds_words(kinds))), "the snapshot's devices differ from the ones opened now (a disk changed size or format?)")
    _ : U32 <- restore.flash_mode(got)
    +bad : String <- pack_check(got)
    die_if(Bool.not(String.is_empty(bad)), bad)
    restore.machine(got, o, kinds)

# x86_64 guests (KVM on a Linux x86_64 host)
# ==========================================
#
# src/x86 decides: the memory map (layout.bend), the bzImage's placement,
# the zero page, the page tables and the boot registers (boot.bend), the
# ACPI tables (acpi.bend), the port IO devices (pio.bend) and the exits
# (xexit.bend). The machine (src/vmm/machine.bend) runs the virtio devices
# as on arm64, its MMIO addresses moved by X86.to_bus; the port machine
# lives in a channel of its own, like the machine's.

def x86.take.got(got: Maybe<&1, Xp.Pio>) -> IO(Xp.Pio):
  match got:
    case None{}:
      IO.die(Xp.Pio, 1, "bend-vmm: port channel closed")
    case Some{p}:
      IO.pure(Xp.Pio, p)

def x86.take(pc: Chan(Xp.Pio)) -> IO(Xp.Pio):
  do IO<Xp.Pio>:
    got : Maybe<&1, Xp.Pio> <- Chan.recv(Xp.Pio, pc)
    x86.take.got(got)

def x86.put(pc: Chan(Xp.Pio), p: Xp.Pio) -> IO(Unit):
  do IO<Unit>:
    _ : Result<&1, &1, Xp.Pio, Unit> <- Chan.send(Xp.Pio, pc, p)
    return Unit{}

# One x86 vCPU: run, hand the exit to the machine or the port machine.
@unsafe def x86.loop(+cpu: U32, +mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    ws : +List<U32> <- H.Hvf.vcpu(cpu, H.Op.run(), 0, 0, 0, 0)
    x86.loop.exit(cpu, mc, pc, done, Xx.XExit.decode(ws))

@unsafe def x86.loop.ctl(+cpu: U32, +mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), ctl: M.Control) -> IO(Unit):
  match ctl:
    case M.Stop{code}:
      do IO<Unit>:
        _ : Result<&1, &1, U32, Unit> <- Chan.send(U32, done, code)
        return Unit{}
    case M.CpuStop{}:
      IO.pure(Unit, Unit{})
    case _:
      x86.loop(cpu, mc, pc, done)

@unsafe def x86.loop.mem(+cpu: U32, +mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), step: M.Step) -> IO(Unit):
  match step:
    case M.Step{m, ctl}:
      do IO<Unit>:
        put(mc, m)
        x86.loop.ctl(cpu, mc, pc, done, ctl)

# The port machine's state, for the next snapshot: handed to the host when
# it changed (a write to the UART's settings, console input; not each byte
# sent).
def x86.keep(same: Bool, +p: Xp.Pio) -> IO(Unit):
  match same:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.x86_pio_put(Xp.Pio.saved(p))
        return Unit{}

@unsafe def x86.loop.io(+cpu: U32, +mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), step: Xp.XStep, +before: +List<U32>) -> IO(Unit):
  match step:
    case Xp.XStep{+p, ctl}:
      do IO<Unit>:
        x86.keep(Xp.Pio.same(before, Xp.Pio.saved(p)), p)
        x86.put(pc, p)
        x86.loop.ctl(cpu, mc, pc, done, ctl)

@unsafe def x86.loop.exit(+cpu: U32, +mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), e: Xx.XExit) -> IO(Unit):
  match e:
    case Xx.XMem{raw}:
      do IO<Unit>:
        m : M.Machine <- take(mc)
        step : M.Step <- interp(cpu, mc, done, M.Step, M.Machine.on_exit(cpu, m, raw))
        x86.loop.mem(cpu, mc, pc, done, step)
    case Xx.XIo{w, port, size, v}:
      do IO<Unit>:
        +p : Xp.Pio <- x86.take(pc)
        +before : +List<U32> = Xp.Pio.saved(p)
        step : Xp.XStep <- interp(cpu, mc, done, Xp.XStep, Xp.Pio.on_io(p, w, port, size, v))
        x86.loop.io(cpu, mc, pc, done, step, before)
    case Xx.XReset{}:
      x86.loop.ctl(cpu, mc, pc, done, M.Stop{1})

@unsafe def x86.spawn(+mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), n: Nat, +cpu: U32) -> IO(Unit):
  match n:
    case 0n:
      IO.pure(Unit, Unit{})
    case 1n+k:
      do IO<Unit>:
        IO.spawn(Unit, x86.loop(cpu, mc, pc, done))
        x86.spawn(mc, pc, done, k, (cpu + 1 : U32))

# Console input on x86: into the 16550's FIFO (as fast as the guest reads
# it) and to the virtio consoles (the machine's input).
@unsafe def x86.feed(+mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), bs: +List<U32>, +tries: U32) -> IO(Unit):
  match bs:
    case Nil{}:
      IO.pure(Unit, Unit{})
    case Con{b, t}:
      +all = {b <> t : +List<U32>}
      do IO<Unit>:
        +p0 : Xp.Pio <- x86.take(pc)
        +room : Nat = Bool.pick(Nat, U32.is_zero(tries), 4096n, Xp.Pio.room(p0))
        +now : +List<U32> = List.take(&2, U32, all, room)
        +p1 : Xp.Pio <- interp(Rt.Route.none(), mc, done, Xp.Pio, Xp.Pio.input(p0, now))
        x86.keep(False{}, p1)
        x86.put(pc, p1)
        m0 : M.Machine <- take(mc)
        m1 : M.Machine <- interp(Rt.Route.none(), mc, done, M.Machine, M.Machine.input(m0, now))
        put(mc, m1)
        IO.sleep(Bool.pick(U32, List.is_empty(&2, U32, List.drop(&2, U32, all, room)), 0, 2))
        x86.feed(mc, pc, done, List.drop(&2, U32, all, room), Bool.pick(U32, Nat.is_eq(room, 0n), (tries - 1 : U32), 250))

@unsafe def x86.key(+mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), k: Es.Key) -> IO(Unit):
  match k:
    case Es.KBytes{bs}:
      x86.feed(mc, pc, done, bs, 250)
    case _:
      input_key(mc, done, k)

@unsafe def x86.keys(+mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), ks: +List<Es.Key>) -> IO(Unit):
  match ks:
    case Nil{}:
      IO.pure(Unit, Unit{})
    case Con{k, rest}:
      do IO<Unit>:
        x86.key(mc, pc, done, k)
        x86.keys(mc, pc, done, rest)

@unsafe def x86.input.fed(+mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), r: Es.Esc & +List<Es.Key>) -> IO(Unit):
  match r:
    case (e, ks):
      do IO<Unit>:
        x86.keys(mc, pc, done, ks)
        x86.input(mc, pc, done, e)

@unsafe def x86.input.go(eof: Bool, +mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), bs: +List<U32>, e: Es.Esc) -> IO(Unit):
  match eof:
    case True{}:
      IO.pure(Unit, Unit{})
    case False{}:
      x86.input.fed(mc, pc, done, Es.Esc.feed(bs, e))

@unsafe def x86.input(+mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32), e: Es.Esc) -> IO(Unit):
  do IO<Unit>:
    +bs : +List<U32> <- H.Hvf.stdin_wait(64)
    x86.input.go(List.is_empty(&2, U32, bs), mc, pc, done, bs, e)

@unsafe def x86.input_start(+mc: Chan(M.Machine), +pc: Chan(Xp.Pio), +done: Chan(U32)) -> IO(Unit):
  do IO<Unit>:
    tty : U32 <- H.Hvf.stdin_tty()
    x86.input(mc, pc, done, Es.Esc.new(U32.is_ne(tty, 0)))

@unsafe def x86.run(+cpus: U32, +mc: Chan(M.Machine), +done: Chan(U32), +ctl: String, fwd: String, p0: Xp.Pio) -> IO(Unit):
  do IO<Unit>:
    +pc : Chan(Xp.Pio) <- Chan.new(Xp.Pio, 1)
    # (the line as the state says: a restored UART may have an interrupt
    # pending)
    p1 : Xp.Pio <- interp(Rt.Route.none(), mc, done, Xp.Pio, Xp.Pio.input(p0, []))
    x86.put(pc, p1)
    resolver()
    forwards(0, Cli.Fwd.specs(fwd), mc, done)
    x86.spawn(mc, pc, done, U32.to_nat(cpus), 0)
    IO.spawn(Unit, x86.input_start(mc, pc, done))
    IO.spawn(Unit, signals(True{}, mc, done))
    IO.spawn(Unit, vs_accept_loop(mc, done))
    IO.spawn(Unit, lan_loop(mc, done))
    IO.spawn(Unit, balloon_poll(mc, done))
    control(String.is_empty(ctl), ctl, mc, done)
    got : Maybe<&1, U32> <- Chan.recv(U32, done)
    +code : U32 = Maybe.default(&1, U32, got, 2)
    stopped(code)

def x86.vcpus(n: Nat, +cpu: U32) -> IO(U32):
  match n:
    case 0n:
      IO.pure(U32, 0)
    case 1n+k:
      do IO<U32>:
        +rc : U32 <- H.Host.vcpu_create(cpu)
        +rest : U32 <- x86.vcpus(k, (cpu + 1 : U32))
        return Bool.pick(U32, U32.is_zero(rc), rest, rc)

# Loads the bzImage, the initrd and the boot structures; starts every vCPU.
def x86.boot.placed(lay: Maybe<&2, Xb.BzLayout>, +info: Xb.BzInfo, +head: +List<U32>, o: Op.Opts, +nslots: U32) -> IO(U32):
  match lay o:
    case None{} _:
      IO.die(U32, 1, "bend-vmm: the kernel and initrd do not fit in RAM")
    case Some{Xb.BzLayout{+load, +k, +rd, +rdlen}} Op.Opts{+kernel, +initrd, p, +cmdline, +mem, +cpus, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
          do IO<U32>:
            +klen : U32 <- H.Host.load(kernel, load)
            die_if(U32.is_eq(klen, err()), "cannot load the kernel")
            +got : U32 <- place_initrd(U32.is_ne(rdlen, 0), initrd, U.U64{0, rd})
            die_if(U32.is_ne(got, rdlen), "loading the initrd")
            _ : U32 <- H.Host.write(U.U64{0, X.X86.cmdline()}, Xb.Bz.cmdline(info, Xb.Bz.cmdline_for(cmdline)))
            _ : U32 <- H.Host.write(U.U64{0, X.X86.acpi()}, Xa.Acpi.tables(X.X86.acpi(), cpus, nslots))
            _ : U32 <- H.Host.write(U.U64{0, X.X86.zero_page()}, Xb.Bz.zero_page(info, head, ram_bytes(mem), Xb.BzLayout{load, k, rd, rdlen}, X.X86.acpi()))
            _ : U32 <- H.Host.write(U.U64{0, X.X86.reset_vector()}, Xb.Boot.reset_stub())
            _ : U32 <- H.Host.write(U.U64{0, X.X86.gdt()}, Xb.Boot.gdt())
            _ : U32 <- H.Host.write(U.U64{0, X.X86.pml4()}, Xb.Boot.pml4())
            _ : U32 <- H.Host.write(U.U64{0, X.X86.pdpt()}, Xb.Boot.pdpt())
            _ : U32 <- H.Host.write(U.U64{0, X.X86.pd()}, Xb.Boot.pd())
            +vc : U32 <- x86.vcpus(U32.to_nat(cpus), 0)
            die_if(U32.is_ne(vc, 0), "cannot create the vCPUs")
            H.Hvf.x86_boot(0, Xb.Boot.regs(U.U64.lo(k)))

def x86.boot.parsed(info: Maybe<&2, Xb.BzInfo>, +head: +List<U32>, +o: Op.Opts, +flen: U32, +ilen: U32, +nslots: U32) -> IO(U32):
  match info:
    case None{}:
      IO.die(U32, 1, "bend-vmm: the kernel is not an x86_64 bzImage with a 64-bit entry (boot protocol 2.12 or later)")
    case Some{+i}:
      x86.boot.placed(Xb.Bz.layout(i, ram_bytes(Op.Opts.mem(o)), flen, ilen), i, head, o, nslots)

def x86.initrd(o: Op.Opts) -> String:
  match o:
    case Op.Opts{k, initrd, p, c, m, cpus, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
      initrd

# What x86_64 does not have yet: UEFI, a bare-metal payload, a display.
def x86.unsupported(o: Op.Opts) -> String:
  match o:
    case Op.Opts{kernel, i, payload, c, m, cpus, d, sh, rs, ct, vk, dp, fw, nv, fd, ln}:
      Bool.pick(String, Bool.not(String.is_empty(fw)), "--firmware",
      Bool.pick(String, Bool.not(String.is_empty(payload)), "--payload",
      Bool.pick(String, Bool.not(String.is_empty(dp)), "--display",
      Bool.pick(String, String.is_empty(kernel), "a VM without --kernel", ""))))

@unsafe def x86.boot_fresh(+o: Op.Opts) -> IO(Unit):
  do IO<Unit>:
    +no : String = x86.unsupported(o)
    die_if(Bool.not(String.is_empty(no)), no ++ " is not supported on x86_64 yet")
    args : List<String> <- H.Hvf.args()
    +prog : U32 <- H.Hvf.prog()
    +given : List<String> = List.drop(&1, String, args, U32.to_nat(prog))
    +bv : String = Cli.Cli.find(given, "--balloon")
    +kinds : +List<D.DevKind> <- devices(o, Cli.Cli.balloon_on(bv), Cli.Cli.balloon_auto(bv), Cli.Cli.balloon_max(bv), devices.pack(Cli.Cli.find(given, "--pack")))
    +nslots : U32 = U32.from_nat(List.length(&2, D.DevKind, kinds))
    die_if(U32.is_gt(nslots, X.X86.slots_with_lines()), "too many devices for x86_64 (at most " ++ U32.show(X.X86.slots_with_lines()) ++ ")")
    +su : U32 <- H.Hvf.x86_setup(X.X86.gsi_table(), Xb.Boot.cpuid_rules(), X.X86.kvm_words(), X.X86.pic_words())
    die_if(U32.is_ne(su, 0), "cannot set up the x86_64 machine")
    +rc : U32 <- H.Host.vm_init(Op.Opts.mem(o), L.Layout.gicd_base(), L.Layout.gicr_base(), U.U64.zero(), Op.Opts.cpus(o))
    die_if(U32.is_ne(rc, 0), "cannot create the VM (step " ++ U32.show(rc) ++ ")")
    _ : U32 <- H.Hvf.snap_plans(X.X86.vm_plan(), X.X86.cpu_plan())
    +head : +List<U32> <- H.Host.head_n(Op.Opts.kernel(o), Xb.Bz.head_len())
    +flen : U32 <- H.Hvf.file_size(Op.Opts.kernel(o))
    +rlen : U32 <- H.Hvf.file_size(x86.initrd(o))
    +ilen : U32 = Bool.pick(U32, U32.is_eq(rlen, err()), 0, rlen)
    +br : U32 <- x86.boot.parsed(Xb.Bz.parse(head), head, o, flen, ilen, nslots)
    die_if(U32.is_ne(br, 0), "cannot set the boot registers")
    +mc : Chan(M.Machine) <- Chan.new(M.Machine, 1)
    put(mc, M.Machine.new(U32.to_nat(Op.Opts.cpus(o)), kinds))
    +done : Chan(U32) <- Chan.new(U32, 4)
    x86.run(Op.Opts.cpus(o), mc, done, Op.Opts.control(o), Op.Opts.forward(o), Xp.Pio.new())

@unsafe def boot_fresh.arm(+o: Op.Opts) -> IO(Unit):
  do IO<Unit>:
    +rc : U32 <- H.Host.vm_init(Op.Opts.mem(o), L.Layout.gicd_base(), L.Layout.gicr_base(), ram(), Op.Opts.cpus(o))
    die_if(U32.is_ne(rc, 0), "cannot create the VM (step " ++ U32.show(rc) ++ ")")
    display.map(display_of(Op.Opts.display(o)))
    args : List<String> <- H.Hvf.args()
    +prog : U32 <- H.Hvf.prog()
    +given : List<String> = List.drop(&1, String, args, U32.to_nat(prog))
    +bv : String = Cli.Cli.find(given, "--balloon")
    +kinds : +List<D.DevKind> <- devices(o, Cli.Cli.balloon_on(bv), Cli.Cli.balloon_auto(bv), Cli.Cli.balloon_max(bv), devices.pack(Cli.Cli.find(given, "--pack")))
    entry : U.U64 & U.U64 <- boot(o, List.length(&2, D.DevKind, kinds))
    start(o, kinds, entry)

@unsafe def boot_fresh.arch(x86: Bool, +o: Op.Opts) -> IO(Unit):
  match x86:
    case True{}:
      x86.boot_fresh(o)
    case False{}:
      boot_fresh.arm(o)

@unsafe def boot_fresh(+o: Op.Opts) -> IO(Unit):
  do IO<Unit>:
    +arch : U32 <- H.Hvf.arch()
    boot_fresh.arch(U32.is_eq(arch, 1), o)

# An x86_64 restore: the VM made as at boot (X86's setup, RAM at 0), RAM
# mapped from the snapshot, every saved vCPU created (each takes its
# registers as it is), then the VM's state (the interrupt controllers, the
# PIT, the clock, the port machine), and the vCPUs run.
@unsafe def x86.restore.machine(got: Maybe<&2, M.Machine>, +o: Op.Opts) -> IO(Unit):
  match got:
    case None{}:
      IO.die(Unit, 1, "bend-vmm: the snapshot's machine state does not decode")
    case Some{m}:
      do IO<Unit>:
        +vc : U32 <- x86.vcpus(U32.to_nat(Op.Opts.cpus(o)), 0)
        die_if(U32.is_ne(vc, 0), "cannot create the vCPUs")
        gic : U32 <- H.Hvf.snap_gic()
        die_if(U32.is_ne(gic, 0), "cannot restore the VM's state")
        ws : +List<U32> <- H.Hvf.x86_pio_get()
        +mc : Chan(M.Machine) <- Chan.new(M.Machine, 1)
        put(mc, forget_net(m))
        +done : Chan(U32) <- Chan.new(U32, 4)
        log_err("bend-vmm: restored")
        x86.run(Op.Opts.cpus(o), mc, done, Op.Opts.control(o), Op.Opts.forward(o), Xp.Pio.restored(ws))

@unsafe def x86.restore(+path: String, +now: Op.Opts) -> IO(Unit):
  do IO<Unit>:
    +st : +List<U32> <- H.Hvf.snap_open(path)
    die_if(U32.is_ne(H.Host.first(st), 0), "cannot read the snapshot (" ++ U32.show(H.Host.first(st)) ++ ")")
    hb : +List<U32> <- H.Hvf.snap_peek(0, 0, 40)
    +l : Sf.Layout <- snap.start(Sf.Snapf.head(Sf.Snapf.version(Sf.Snapf.word(st, 1n)), hb), Sf.Snapf.u64_at(st, 2n))
    saved : List<String> <- H.Hvf.snap_args()
    +prog : U32 <- H.Hvf.prog()
    +o0 : Op.Opts = Op.Restore.opts(List.drop(&1, String, saved, Nat.sub(U32.to_nat(prog), 1n)), now)
    +o : Op.Opts = Op.Opts.with_size(o0, Sf.Snapf.mem_mib(l), Sf.Snapf.cpus(l, Op.Opts.cpus(o0)))
    die_if(Bool.not(Sf.Snapf.agrees(l, U.U64.zero())), "the snapshot's header does not describe a machine this host makes")
    +why : String = Op.Restore.differs(o, now)
    die_if(Bool.not(String.is_empty(why)), why)
    tagged : List<String> <- H.Hvf.snap_args()
    +back : U32 <- dsnap.run(Ds.Dsnap.restore(path, Ds.Dsnap.gen_of(tagged), Ds.Dsnap.writable(Op.Opts.disk(o))), 0)
    die_if(U32.is_ne(back, 0), "cannot set the disks back from the snapshot's copies (" ++ U32.show(back) ++ "): are " ++ path ++ ".*.disk* there?")
    +su : U32 <- H.Hvf.x86_setup(X.X86.gsi_table(), Xb.Boot.cpuid_rules(), X.X86.kvm_words(), X.X86.pic_words())
    die_if(U32.is_ne(su, 0), "cannot set up the x86_64 machine")
    +vm : U32 <- H.Host.vm_init(Op.Opts.mem(o), L.Layout.gicd_base(), L.Layout.gicr_base(), U.U64.zero(), Op.Opts.cpus(o))
    die_if(U32.is_ne(vm, 0), "cannot create the VM (step " ++ U32.show(vm) ++ ")")
    _ : U32 <- H.Hvf.snap_plans(X.X86.vm_plan(), X.X86.cpu_plan())
    ws : +List<U32> <- H.Hvf.snap_machine()
    +got : Maybe<&2, M.Machine> = Snap.Snap.decode(ws)
    +kinds : +List<D.DevKind> <- devices(o, has_balloon(machine_kinds(got)), has_auto_balloon(machine_kinds(got)), balloon_pct(machine_kinds(got)), pack_kinds(machine_kinds(got)))
    die_if(Bool.not(words_eq(kinds_words(machine_kinds(got)), kinds_words(kinds))), "the snapshot's devices differ from the ones opened now (a disk changed size or format?)")
    +bad : String <- pack_check(got)
    die_if(Bool.not(String.is_empty(bad)), bad)
    x86.restore.machine(got, o)

@unsafe def restore.arch(x86: Bool, +o: Op.Opts) -> IO(Unit):
  match x86:
    case True{}:
      x86.restore(Op.Opts.restore(o), o)
    case False{}:
      restore(Op.Opts.restore(o), o)

@unsafe def main.mode(fresh: Bool, +o: Op.Opts) -> IO(Unit):
  match fresh:
    case True{}:
      boot_fresh(o)
    case False{}:
      do IO<Unit>:
        +arch : U32 <- H.Hvf.arch()
        restore.arch(U32.is_eq(arch, 1), o)

def usage() -> String:
  String.join([
    "usage: bend-vmm --kernel Image [--initrd FILE] [--cmdline \"...\"] [--mem MiB] [--cpus N]",
    "                [--disk IMG[:ro][:nocache],...] [--share DIR] [--vsock PATH] [--control PATH]",
    "                [--display WxH[,headless]] [--forward [ADDR:]HOSTPORT:GUESTPORT,...]",
    "                [--lan DIR,ip=A.B.C.D/N[,mac=xx:xx:xx:xx:xx:xx]] [--share DIR,quota=SIZE,inodes=N]",
    "                [--console-log PATH,max=SIZE[,keep=N]] [--balloon auto|auto,max=PCT|free-page-reporting|off]",
    "                [--pmem FILE]",
    "       bend-vmm --firmware CODE.fd --vars VARS.fd [--disk IMG] ...   (UEFI)",
    "       bend-vmm --restore SNAPSHOT [--disk, --share, ... as taken] [--control PATH] [--forward ...]",
    "       bend-vmm --payload FILE.bin                                   (bare metal)",
    "       bend-vmm --version",
    "",
    "VM folders (DIR: a VM's folder, default .):",
    "       bend-vmm create DIR [options as above]       DIR/vm.conf (relative paths are DIR's)",
    "       bend-vmm run [DIR]                           run it (its control socket: DIR/control.sock)",
    "       bend-vmm status|pause|resume|stop|powerdown [--vm DIR]",
    "       bend-vmm snapshot [NAME] [--note TEXT] [--vm DIR]   memory and disks (disks of a stopped VM)",
    "       bend-vmm sparsify [IMG...] [--vm DIR]   a stopped VM's unused ext4 space back to the host",
    "       bend-vmm snapshots [--vm DIR]",
    "       bend-vmm restore NAME [--vm DIR]             saves the current state first, then runs NAME",
    "       bend-vmm snapshot-rm NAME [--vm DIR]",
    "       bend-vmm prune --keep N [--vm DIR]",
    "       bend-vmm ctl SOCKET COMMAND...               a raw --control command"], "\n")

def main.info.pick(+first: String) -> Maybe<&2, String>:
  Bool.pick(Maybe<&2, String>, String.eq(first, "--version"), Some{"bend-vmm " ++ Ver.Version.name()},
    Bool.pick(Maybe<&2, String>, String.eq(first, "--help") || String.eq(first, "-h"), Some{usage()}, None{}))

# The first argument asks for the version or the usage (so does none).
def main.info(args: List<String>) -> Maybe<&2, String>:
  match args:
    case Nil{}:
      Some{usage()}
    case first <> rest:
      main.info.pick(first)

# --console-log PATH,max=SIZE[,keep=N]: the guest's console goes to PATH,
# which rotates once it holds max bytes (src/dev/conlog.bend decides,
# looking every 250 ms: it may pass max by what the guest prints meanwhile).
# A rotation: Bend's renames (Log.moves), then a new log.
def console_log.renames(ms: List<Cl.Rename>) -> IO(Unit):
  match ms:
    case Nil{}:
      do IO<Unit>:
        _ : U32 <- H.Hvf.console_reopen()
        return Unit{}
    case Con{m, rest}:
      match m:
        case Cl.Rename{from, to}:
          do IO<Unit>:
            _ : U32 <- H.Hvf.rename(from, to)
            console_log.renames(rest)

def console_log.rotate(go: Bool, +path: String, keep: U32) -> IO(Unit):
  match go:
    case True{}:
      console_log.renames(Cl.Log.moves(path, keep))
    case False{}:
      IO.pure(Unit, Unit{})

@unsafe def console_log.loop(+path: String, +max: U.U64, +keep: U32) -> IO(Unit):
  do IO<Unit>:
    IO.sleep(250)
    +ws : +List<U32> <- H.Hvf.console_size()
    console_log.rotate(Cl.Log.rotate(U.U64{H.Host.first(ws), H.Host.first(List.drop(&2, U32, ws, 1n))}, max), path, keep)
    console_log.loop(path, max, keep)

@unsafe def console_log(spec: Maybe<&2, Cli.ConLog>) -> IO(Unit):
  match spec:
    case None{}:
      IO.pure(Unit, Unit{})
    case Some{Cli.ConLog{+path, max, keep}}:
      do IO<Unit>:
        +rc : U32 <- H.Hvf.console_log(path, Hf.Files.private())
        die_if(U32.is_ne(rc, 0), "cannot open the console log " ++ path ++ " (" ++ U32.show(rc) ++ ")")
        IO.spawn(Unit, console_log.loop(path, max, keep))

@unsafe def main.go(info: Maybe<&2, String>, +args: List<String>) -> IO(Unit):
  match info:
    case Some{text}:
      IO.print(text)
    case None{}:
      do IO<Unit>:
        +why : String = Cli.Cli.check(args)
        die_if(Bool.not(String.is_empty(why)), why ++ " (bend-vmm --help)")
        console_log(Cli.Cli.conlog(Cli.Cli.find(args, "--console-log")))
        +o : Op.Opts = Op.Opts.parse(args, Op.Opts.default())
        main.mode(String.is_empty(Op.Opts.restore(o)), o)

# Arguments as the host keeps them: each one's bytes, then a 0.
def args_bytes(args: List<String>) -> +List<U32>:
  match args:
    case Nil{}:
      []
    case Con{a, rest}:
      List.append(&2, U32, B.Bytes.of_cstring(a), args_bytes(rest))

# The VMM as a library (one VM per process: the host layer's state is the
# process's). prog is how this program starts the VMM again, on a guest
# reset (Hvf.reexec) and in a snapshot's saved command line: ["bend-vmm"],
# or a caller's ["vk8s", "vmm"]. flags are the VMM's options, as on the
# command line. Errors end the process (IO.die); so do quit and power off.
@unsafe def Vmm.run(+prog: List<String>, +flags: List<String>) -> IO(Unit):
  do IO<Unit>:
    _ : U32 <- H.Hvf.set_args(List.append(&2, U32, args_bytes(prog), args_bytes(flags)))
    _ : U32 <- H.Hvf.set_prog(U32.from_nat(List.length(&1, String, prog)))
    +sys : String <- H.Hvf.exe_path()
    _ : U32 <- H.Hvf.set_exec(Hf.Files.exec_path(sys, Maybe.default(&1, String, List.head(&1, String, prog), "")))
    _ : U32 <- H.Hvf.net_limits(Lim.Lim.wire(Lim.Lim.default()))
    _ : U32 <- H.Hvf.out_limits(Cl.Out.backlog(), Cl.Out.batch_us())
    _ : U32 <- H.Hvf.tty_mode(Bool.to_u32(Es.Esc.raw_input()), Bool.to_u32(Es.Esc.out_crlf()))
    _ : U32 <- H.Host.fds()
    _ : U32 <- H.Hvf.signals(Ck.Clients.mask(Ck.Clients.signals()))
    _ : U32 <- H.Hvf.accept_retry(Ck.Clients.full_retry_ms())
    main.go(main.info(flags), flags)

# A command line: a command (bend-vmm create, run, snapshot, restore ...:
# host/api.bend runs it, Vmm.run its VM) or a VM's options.
@unsafe def main.cmd(none: Bool, +prog: List<String>, +rest: List<String>, s: Cm.Sub) -> IO(Unit):
  match none:
    case True{}:
      Vmm.run(prog, rest)
    case False{}:
      Api.cli(p => f => Vmm.run(p, f), prog, s)

@unsafe def main() -> IO(Unit):
  do IO<Unit>:
    +args : List<String> <- IO.args()
    +s : Cm.Sub = Cm.Sub.parse(Cm.Sub.l2(List.drop(&1, String, args, 1n)))
    main.cmd(Api.cli.none(s), List.take(&1, String, args, 1n), List.drop(&1, String, args, 1n), s)

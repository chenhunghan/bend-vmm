#!/usr/bin/env bash
# Level 4 of the verification ladder (docs/DESIGN.md): builds the host layer
# and runs real guests on this host's hypervisor: Hypervisor.framework on
# macOS (Apple Silicon), KVM on Linux (arm64 or x86_64, /dev/kvm). On an
# x86_64 host the guest is Alpine's x86_64 virt kernel
# (scripts/guest-assets-x86.sh) and what x86_64 guests do not have yet is
# skipped: bare-metal payloads, the display, UEFI.
# CHECK_SLOW=N stretches every timeout and pause N times (an emulated host,
# such as scripts/lima/linux-host.sh on an M1/M2 Mac); SKIP_NATIVE=1 skips
# the native test build; SKIP_BUILD=1 uses the binaries already in out/
# (bend-vmm, smoke, the guest payloads), as scripts/ci/emulated-kvm.sh does.
#   1. smoke: a bare-metal payload prints through UART traps and powers off
#      through PSCI, driven by host/smoke.bend (host effects only).
#   2. (when host/main.bend exists) the same payloads on the full machine.
#   3. Linux (scripts/linux-assets.sh) boots to its init marker and powers off.
#   4. the guest suite (tests/guest/rootfs/tests.sh), net, 9p, vsock, port
#      forwarding (--forward), console; 5b-5m the NAT, the share and the
#      disk under faults and load (a FIFO and symlinks in a share, UDP
#      flow expiry, network and disk at once).
#   5. lifecycle: pause, resume, snapshot, restore; SIGTERM and powerdown
#      press the guest's power button.
#   6. display: screendump, and the virtio keyboard and tablet driven through
#      the control socket's type and pointer commands.
#   7. UEFI: edk2 firmware boots Alpine's ISO (GRUB, Linux); an EFI variable
#      written by Linux survives a reboot in the --vars file.
#   8. qcow2 (with qemu-img): a qcow2 over a raw backing file, a compressed
#      image and a fresh one read and written by the guest; qemu-img checks
#      them and reads back what the guest wrote; a second bend-vmm cannot
#      open an image one writes, two overlays share a backing file.
#   9. (macOS) a disk image on a full host volume: guest writes fail (IOERR)
#      instead of being lost.
set -uo pipefail
cd "$(dirname "$0")/.."
host=$(uname -s)-$(uname -m)
X86=0
case "$host" in
  Darwin-arm64) ;;
  Linux-aarch64) [ -w /dev/kvm ] || { echo "check-host: needs /dev/kvm"; exit 2; } ;;
  Linux-x86_64) [ -w /dev/kvm ] || { echo "check-host: needs /dev/kvm"; exit 2; }; X86=1 ;;
  *) echo "check-host: needs macOS on Apple Silicon or Linux (arm64, x86_64) with KVM"; exit 2 ;;
esac
# The guest: its kernel (GIMG uncompressed where the architecture has one,
# GZ compressed), its initramfs, its console, where its disks go, and the
# kernel of the minimal boot (LK, LI).
if [ $X86 = 1 ]; then
  GIMG=out/x86/vmlinuz-virt; GZ=$GIMG; GI=out/x86/guest.cpio; GCON=console=ttyS0; GDIR=out/x86; LK=$GIMG; LI=$GI
else
  GIMG=out/guest/Image; GZ=out/guest/vmlinuz; GI=out/guest/guest.cpio; GCON=console=ttyAMA0; GDIR=out/guest; LK=out/linux/linux; LI=out/linux/initrd.cpio
fi
# arm64 guests only (bare-metal payloads, the display, UEFI)
arm() { [ $X86 = 0 ]; }
# the guest, for the Python checks (absolute: a VM folder keeps its paths)
export BEND_GUEST_KERNEL=$PWD/$GIMG BEND_GUEST_INITRD=$PWD/$GI BEND_GUEST_CONSOLE=$GCON
SLOW=${CHECK_SLOW:-1}
# sleep and alarm, stretched by CHECK_SLOW
slp() { sleep $(( $1 * SLOW )); }
alarm() { local t=$1; shift; perl -e 'alarm shift; exec @ARGV' $(( t * SLOW )) "$@"; }
fail=0
# Build artifacts go when the check ends (scripts/clean.sh keeps downloaded assets).
trap 'scripts/clean.sh' EXIT
red() { printf '\033[31m%s\033[0m\n' "$*"; }
grn() { printf '\033[32m%s\033[0m\n' "$*"; }

# drive <timeout-s> [<pattern> <text>]... -- <cmd...>: types each text once
# its pattern shows (scripts/drive.py), the timeout stretched by CHECK_SLOW.
drive() { local t=$1; shift; python3 scripts/drive.py $(( t * SLOW )) "$@"; }

# expect <name> <timeout-s> <pattern> <cmd...>: runs cmd, requires pattern in its output.
expect() {
  name=$1 secs=$2 pat=$3; shift 3
  out=$( (alarm "$secs" "$@") 2>&1 )
  if grep -q -- "$pat" <<<"$out"; then grn "ok: $name"; else red "failed: $name"; echo "$out" | tail -20; fail=1; fi
}

# waitlog <file> <pattern> <timeout-s>: waits until pattern shows in file
# (the timeout stretched by CHECK_SLOW); fails when it does not.
waitlog() {
  for _ in $(seq $(( $3 * SLOW * 5 ))); do grep -aq -- "$2" "$1" 2>/dev/null && return 0; sleep 0.2; done
  return 1
}

if [ "${SKIP_NATIVE:-0}" != 1 ]; then
  echo "== native tests"
  scripts/check-native.sh 2 | tail -1 | grep -q "CHECK-NATIVE OK" || { red "native tests failed (scripts/check-native.sh)"; fail=1; }
fi

echo "== build"
if [ "${SKIP_BUILD:-0}" != 1 ]; then
  if arm; then
    for g in tests/guest/*.S; do scripts/guest.sh "$(basename "$g" .S)" >/dev/null || fail=1; done
    scripts/build.sh host/smoke.bend out/smoke >/dev/null || { red "smoke build failed"; exit 1; }
  fi
fi

if arm; then
  echo "== 1. host smoke"
  expect "smoke prints" 20 "hello from the guest" ./out/smoke out/guest/hello.bin
  expect "smoke powers off" 20 "smoke: done 1" ./out/smoke out/guest/hello.bin
fi

if [ -f host/main.bend ]; then
  echo "== 2. machine"
  [ "${SKIP_BUILD:-0}" = 1 ] || scripts/build.sh host/main.bend out/bend-vmm >/dev/null || { red "bend-vmm build failed"; exit 1; }
  if [ "$(uname -s)" = Linux ]; then   # libX11 is loaded by --display only (scripts/x11-lazy.sh)
    if ldd out/bend-vmm | grep -q libX11; then red "bend-vmm links libX11"; fail=1; else grn "ok: no libX11 link"; fi
  fi
  arm && expect "machine hello" 20 "hello from the guest" ./out/bend-vmm --payload out/guest/hello.bin
  # the package's host file calls (main.bend's Fs), for programs that embed the VMM
  # (built here even under SKIP_BUILD when missing: CI's emulated run builds only bend-vmm and smoke ahead)
  if { [ "${SKIP_BUILD:-0}" = 1 ] && [ -x out/files_smoke ]; } || scripts/build.sh host/files_smoke.bend out/files_smoke >/dev/null; then
    fd=$(cd "$(mktemp -d)" && pwd -P); printf 0123456789 > "$fd/blob"; ln -s x/y "$fd/link"; out=$(./out/files_smoke "$fd" 2>&1)
    grep -q "mkdir_p 0 again 0" <<<"$out" && grep -q "facts kind 2 size 10 mtime 1000000000" <<<"$out" && grep -q "missing kind 0" <<<"$out" \
      && grep -q "fsync 0 dir 0, chmod 0 kind 2 size 10 mtime 1000000000, plain True through link False" <<<"$out" && grep -q "rename 0, ls moved," <<<"$out" && grep -q "remove 0 rmdir 0, gone kind 0" <<<"$out" && grep -q "files: done" <<<"$out" \
      && grn "ok: host file calls (Fs: mkdir_p, facts, set_mtime, fsync, chmod, no_symlinks, rename, ls, remove, rmdir)" || { red "failed: host file calls"; echo "$out"; fail=1; }
    rm -rf "$fd"
  else
    red "files_smoke build failed"; fail=1
  fi
fi

if [ -f host/main.bend ] && [ "${SKIP_LINUX:-0}" != 1 ] && arm; then
  echo "== 3. linux boot"
  scripts/linux-assets.sh >/dev/null || { red "linux assets failed"; exit 1; }
  expect "linux boots to init" 120 "BEND-VMM-BOOT-OK" ./out/bend-vmm --kernel out/linux/linux --initrd out/linux/initrd.cpio
  python3 scripts/kernel-xz-test.py || { red "XZ decoder check failed"; exit 1; }
  python3 - <<'PYXZ' || { red "XZ kernel compression failed"; exit 1; }
import lzma, shutil
with open("out/linux/linux", "rb") as src, lzma.open("out/linux/linux.xz", "wb", preset=1) as dst:
    shutil.copyfileobj(src, dst)
PYXZ
  expect "XZ linux boots to init" 120 "BEND-VMM-BOOT-OK" ./out/bend-vmm --kernel out/linux/linux.xz --initrd out/linux/initrd.cpio
  rm -f out/linux/linux.xz
  expect "linux powers off" 120 "stopped (0)" ./out/bend-vmm --kernel out/linux/linux --initrd out/linux/initrd.cpio
  expect "linux smp (4 cpus)" 120 "Brought up 1 node, 4 CPUs" ./out/bend-vmm --cpus 4 --kernel out/linux/linux --initrd out/linux/initrd.cpio
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 4. guest userspace (Ubuntu's arm64 or Alpine's x86_64 kernel, busybox)"
  if arm; then scripts/guest-assets.sh >/dev/null; else scripts/guest-assets-x86.sh >/dev/null; fi || { red "guest assets failed"; exit 1; }
  dd if=/dev/zero of=$GDIR/disk.img bs=1048576 count=8 2>/dev/null
  printf 'BEND-DISK-SECTOR0' | dd of=$GDIR/disk.img conv=notrunc 2>/dev/null
  cp $GDIR/disk.img $GDIR/disk2.img
  out=$( (alarm 180 ./out/bend-vmm --mem 1024 --cpus 2 --kernel $GIMG --initrd $GI --disk $GDIR/disk.img,$GDIR/disk2.img:ro --cmdline "$GCON bendtest bendcpus=2") 2>&1 )
  if grep -q GUEST-TESTS-DONE <<<"$out" && ! grep -q "GUEST-TEST FAIL" <<<"$out"; then
    grn "ok: guest tests ($(grep -c 'GUEST-TEST PASS' <<<"$out") passed, $(grep -c 'GUEST-TEST SKIP' <<<"$out") skipped)"
  else
    red "failed: guest tests"; grep -a "GUEST" <<<"$out" | tail -20; fail=1
  fi
  # devices: a host HTTP server and a shared directory for the net and 9p tests
  www=$(mktemp -d); share=$(mktemp -d)
  echo BEND-HTTP-OK > "$www/hello.txt"; echo BEND-9P-OK > "$share/hello.txt"
  port=$((20000 + RANDOM % 20000))
  (cd "$www" && exec python3 -m http.server "$port" --bind 127.0.0.1 >/dev/null 2>&1) & http=$!
  slp 1
  out=$( (alarm 120 ./out/bend-vmm --mem 1024 --cpus 2 --kernel $GZ --initrd $GI --share "$share" --cmdline "$GCON bendtest benchttp=$port benchdns bendshare quiet") 2>&1 )
  kill $http 2>/dev/null
  for t in rtc hvc0-write net-dhcp net-ping-gateway net-http net-dns p9-mount p9-read p9-write p9-mkdir; do
    if grep -q "GUEST-TEST PASS $t" <<<"$out"; then grn "ok: guest $t"; else red "failed: guest $t"; fail=1; fi
  done
  grep -q HVC0-MARKER-OK <<<"$out" && grn "ok: hvc0 output reaches the host" || { red "failed: hvc0 output"; fail=1; }
  [ "$(cat "$share/guest.txt" 2>/dev/null)" = from-guest ] && grn "ok: 9p write reaches the host" || { red "failed: 9p write on the host"; fail=1; }
  rm -rf "$www" "$share"
  vs=$(mktemp -d)/v.sock
  out=$( (alarm 120 python3 scripts/vsock-test.py "$vs" ./out/bend-vmm --mem 512 --kernel $GZ --initrd $GI --vsock "$vs" --cmdline "$GCON bendtest bendvsock quiet") 2>&1 )
  grep -q "GUEST-TEST PASS vsock-client" <<<"$out" && grn "ok: vsock guest -> host (Unix socket ${vs##*/}_1234)" || { red "failed: vsock guest -> host"; fail=1; }
  grep -q "GUEST-TEST PASS vsock-server" <<<"$out" && grep -q HOST-VSOCK-OK <<<"$out" && grn "ok: vsock host -> guest (CONNECT 5000)" || { red "failed: vsock host -> guest"; grep -a -i vsock <<<"$out" | tail -5; fail=1; }
  # bulk both ways (a full credit window and more; packets split to the
  # guest's buffers): 4 MiB from a host program, 4 MiB to one (the guest's
  # bench program is arm64's)
  if arm; then
    python3 -c "import socket,sys; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1]); s.listen(1); c,_=s.accept(); c.sendall(bytes(4194304)); c.close()" "${vs}_7001" & src=$!
    python3 -c "
import socket,sys
s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1]); s.listen(1); c,_=s.accept(); n=0
while True:
  b=c.recv(1<<20)
  if not b: break
  n+=len(b)
open(sys.argv[2],'w').write(str(n))" "${vs}_7000" "$(dirname "$vs")/got" & sink=$!
    sleep 1
    out=$(drive 120 "busybox shell" '/bin/bench vrecv 7001; /bin/bench vsend 7000 4194304; echo VS-DONE\n' "VS-DONE" 'poweroff -f\n' -- \
      ./out/bend-vmm --mem 512 --cpus 2 --kernel $GIMG --initrd $GI --vsock "$vs" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
    wait $src $sink 2>/dev/null
    grep -aq "^BENCH vsock-download-bytes 4194304 B" <<<"$out" && [ "$(cat "$(dirname "$vs")/got" 2>/dev/null)" = 4194304 ] \
      && grn "ok: vsock bulk both ways (4 MiB each: $(grep -a '^BENCH vsock-download ' <<<"$out" | cut -d' ' -f3) / $(grep -a '^BENCH vsock-upload' <<<"$out" | cut -d' ' -f3) MB/s)" \
      || { red "failed: vsock bulk"; grep -a "^BENCH\|bench:" <<<"$out"; echo "host got $(cat "$(dirname "$vs")/got" 2>/dev/null)"; fail=1; }
    kill $src $sink 2>/dev/null
  fi
  # port forwarding (--forward, both forms): a host client reads a guest
  # server's line, then sends 4 MiB to another guest server that counts them
  fport=$((20000 + RANDOM % 20000)); bport=$((fport + 1))
  python3 scripts/forward-test.py $((120 * SLOW)) "$fport" "$bport" 4194304 > "$(dirname "$vs")/fwd.log" 2>&1 & fwd=$!
  out=$(drive 150 "busybox shell" 'echo forward-ok | nc -l -p 8080; echo go | nc -l -p 8081 | wc -c; echo FWD-DONE\n' "FWD-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 512 --cpus 2 --kernel $GIMG --initrd $GI --forward "127.0.0.1:$fport:8080,$bport:8081" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  wait $fwd 2>/dev/null
  hlog=$(cat "$(dirname "$vs")/fwd.log" 2>/dev/null)
  grep -q "^HOST-FWD-LINE forward-ok$" <<<"$hlog" && grn "ok: --forward host -> guest (127.0.0.1:$fport -> 8080)" || { red "failed: --forward"; echo "$hlog"; grep -a -v sysreg <<<"$out" | tail -8; fail=1; }
  grep -q "^HOST-FWD-SENT 4194304$" <<<"$hlog" && grep -aqE '^ *4194304 *$' <<<"$out" && grn "ok: --forward bulk (4 MiB host -> guest, every byte counted)" || { red "failed: --forward bulk"; echo "$hlog" | tail -3; grep -a -v sysreg <<<"$out" | tail -8; fail=1; }
  kill $fwd 2>/dev/null
  # a forward whose host port is taken stops the VMM at startup
  # (the forward test above leaves $fport in TIME_WAIT: the busy listener
  # sets SO_REUSEADDR so that it can bind it, and then holds it listening)
  python3 -c "import socket,sys,time; s=socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(('127.0.0.1', int(sys.argv[1]))); s.listen(1); print('BUSY-UP', flush=True); time.sleep(int(sys.argv[2]))" "$fport" $((40 * SLOW)) > "$(dirname "$vs")/busy.log" 2>&1 & busy=$!
  for _ in $(seq $((50 * SLOW))); do grep -q BUSY-UP "$(dirname "$vs")/busy.log" 2>/dev/null && break; kill -0 $busy 2>/dev/null || break; sleep 0.1; done
  if grep -q BUSY-UP "$(dirname "$vs")/busy.log" 2>/dev/null && kill -0 $busy 2>/dev/null; then
    out=$( (alarm 40 ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --forward "$fport:22" --cmdline "$GCON quiet") 2>&1 < /dev/null)
    kill $busy 2>/dev/null; wait $busy 2>/dev/null
    grep -q "cannot listen on 127.0.0.1:$fport: Address already in use" <<<"$out" && grn "ok: --forward on a taken port is a startup error" || { red "failed: --forward on a taken port"; tail -3 <<<"$out"; fail=1; }
  else
    kill $busy 2>/dev/null; wait $busy 2>/dev/null
    red "failed: --forward on a taken port (the busy listener on 127.0.0.1:$fport did not start)"; cat "$(dirname "$vs")/busy.log" 2>/dev/null; fail=1
  fi
  rm -rf "$(dirname "$vs")"
  out=$( (alarm 120 ./out/bend-vmm --mem 4096 --cpus 8 --kernel $GZ --initrd $GI --disk $GDIR/disk.img --cmdline "$GCON bendtest bendcpus=8 quiet") 2>&1 )
  if grep -q GUEST-TESTS-DONE <<<"$out" && ! grep -q "GUEST-TEST FAIL" <<<"$out"; then grn "ok: 8 cpus, 4 GiB (RAM past 4 GiB)"; else red "failed: 8 cpus, 4 GiB"; grep -a GUEST <<<"$out" | tail; fail=1; fi
  out=$(drive 60 "busybox shell" 'echo hi-$((40+2))\n' "hi-42" 'poweroff -f\n' -- ./out/bend-vmm --mem 1024 --kernel $GIMG --initrd $GI 2>&1)
  if grep -q "^hi-42" <<<"$out"; then grn "ok: console input"; else red "failed: console input"; tail -5 <<<"$out"; fail=1; fi
  # (x86_64: five times, as a reboot once went astray only now and then)
  rb=1; [ $X86 = 1 ] && rb=5; rok=0
  for _ in $(seq $rb); do
    out=$(drive 90 "busybox shell" 'reboot -f\n' "busybox shell" 'poweroff -f\n' -- ./out/bend-vmm --mem 1024 --kernel $GZ --initrd $GI 2>&1)
    if [ "$(grep -c 'GUEST: up' <<<"$out")" = 2 ] && grep -q "stopped (0)" <<<"$out"; then rok=$((rok + 1)); else grep -a -v sysreg <<<"$out" | tail -15; fi
  done
  if [ $rok = $rb ]; then grn "ok: reboot (gzip kernel; $rb of $rb)"; else red "failed: reboot ($rok of $rb)"; fail=1; fi
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5. lifecycle: pause, resume, snapshot, restore"
  t=$(mktemp -d); sock=$t/vm.sock
  ( (slp 8; printf 'echo MARK-$((6*7)) > /tmp/m\n'; slp 40) | ./out/bend-vmm --mem 512 --cpus 2 --kernel $GZ --initrd $GI --control "$sock" --cmdline "$GCON quiet" > "$t/run.log" 2>&1 & )
  slp 12
  [ "$(echo pause | nc -U "$sock")" = paused ] && [ "$(echo status | nc -U "$sock")" = paused ] && grn "ok: pause" || { red "failed: pause"; fail=1; }
  [ "$(echo resume | nc -U "$sock")" = running ] && grn "ok: resume" || { red "failed: resume"; fail=1; }
  # the NAT's DNS server follows the host's resolver (read at each query)
  echo net | nc -U "$sock" | grep -q '^resolver .*: [0-9]*\.[0-9]*\.[0-9]*\.[0-9]*$' && grn "ok: net shows the resolver" || { red "failed: net shows the resolver"; fail=1; }
  [ "$(echo "snapshot $t/vm.snap" | nc -U "$sock")" = saved ] && grn "ok: snapshot ($(du -h "$t/vm.snap" | cut -f1) on disk)" || { red "failed: snapshot"; fail=1; }
  echo quit | nc -U "$sock" >/dev/null; slp 1
  out=$(drive 40 "restored" 'cat /tmp/m\n' "MARK-42" 'poweroff -f\n' -- ./out/bend-vmm --restore "$t/vm.snap" 2>&1)
  grep -q "^MARK-42" <<<"$(tr -d '\r' <<<"$out")" && grep -q "stopped (0)" <<<"$out" && grn "ok: restore (guest RAM and CPUs continue)" || { red "failed: restore"; grep -a -v sysreg <<<"$out" | tail -15; fail=1; }
  # a snapshot cannot choose host files: a restore that names other ones
  # than the snapshot was taken with is refused
  out=$(./out/bend-vmm --restore "$t/vm.snap" --share "$t" 2>&1 < /dev/null)
  grep -q "taken without --share" <<<"$out" && grn "ok: restore refuses host paths the snapshot was not taken with" || { red "failed: restore path check"; tail -3 <<<"$out"; fail=1; }
  # malformed snapshots (src/vmm/snapfile.bend refuses them) end the VMM
  # with an error, never a crash: a cut header, RAM cut short, 65 vCPUs, a
  # machine word count past 2^26
  head -c 30 "$t/vm.snap" > "$t/bad1.snap"
  head -c 1048576 "$t/vm.snap" > "$t/bad2.snap"
  head -c 65536 "$t/vm.snap" > "$t/bad3.snap"; printf 'A' | dd of="$t/bad3.snap" bs=1 seek=12 conv=notrunc 2>/dev/null
  head -c 65536 "$t/vm.snap" > "$t/bad4.snap"
  nargs=$(od -An -tu4 -j32 -N4 "$t/vm.snap" | tr -d ' ')
  printf '\377\377\377\377' | dd of="$t/bad4.snap" bs=1 seek=$((40 + nargs)) conv=notrunc 2>/dev/null
  ok=1
  for b in 1 2 3 4; do
    out=$(./out/bend-vmm --restore "$t/bad$b.snap" 2>&1 < /dev/null); code=$?
    [ $code = 1 ] && grep -q "cannot read the snapshot (22)" <<<"$out" || { ok=0; echo "bad$b: exit $code: $(tail -1 <<<"$out")"; }
  done
  [ $ok = 1 ] && grn "ok: restore refuses malformed snapshots (cut header, RAM cut short, 65 vCPUs, 2^32 machine words)" || { red "failed: malformed snapshots"; fail=1; }
  # a snapshot of a restored VM (its command line is the restore's: no
  # --mem, no --cpus; the header says), written over the very file its RAM
  # is mapped from (a new file renamed into place), restores again
  ( (slp 30) | ./out/bend-vmm --restore "$t/vm.snap" --control "$t/c.sock" > "$t/c.log" 2>&1 & )
  slp 4
  r=$(echo "snapshot $t/vm.snap" | nc -U "$t/c.sock"); echo quit | nc -U "$t/c.sock" > /dev/null; slp 2
  out=$(drive 40 "restored" 'echo CHAIN-$((6*7)) $(nproc)\n' "CHAIN-42" 'poweroff -f\n' -- ./out/bend-vmm --restore "$t/vm.snap" 2>&1)
  [ "$r" = saved ] && grep -q "^CHAIN-42 2" <<<"$(tr -d '\r' <<<"$out")" && ! ls "$t"/*.bend-vmm-tmp > /dev/null 2>&1 \
    && grn "ok: a restored VM snapshots over its own file, and that restores (2 vCPUs)" || { red "failed: snapshot of a restored VM ($r)"; tail -5 <<<"$out"; fail=1; }
  # SIGTERM, and the control socket's powerdown, press the guest's power
  # button (the virtio keyboard's KEY_POWER): the guest powers off
  for how in sigterm powerdown; do
    ./out/bend-vmm --mem 256 --kernel $GZ --initrd $GI --control "$t/p.sock" --cmdline "$GCON quiet" < /dev/null > "$t/p.log" 2>&1 & p=$!
    slp 6
    if [ $how = sigterm ]; then kill -TERM $p; else [ "$(echo powerdown | nc -U "$t/p.sock")" = "powering down" ] || echo "no reply" >> "$t/p.log"; fi
    for i in $(seq $((16 * SLOW))); do kill -0 $p 2>/dev/null || break; sleep 0.5; done
    kill -9 $p 2>/dev/null; wait $p; code=$?
    [ $code = 0 ] && grep -q "GUEST: power button" "$t/p.log" && grn "ok: $how powers the guest off (its power button)" || { red "failed: $how (exit $code)"; tail -5 "$t/p.log"; fail=1; }
  done
  rm -rf "$t"
  # Where the VMM listens (src/vmm/hostfiles.bend): a file at the path is
  # refused and kept; a running VMM's socket is refused (that VMM keeps
  # answering on it); a dead one (its VMM killed) is replaced. A LAN
  # directory others may enter is refused.
  t=$(mktemp -d); echo keep > "$t/notes"; mkdir -m 755 "$t/lan"
  vm() { ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --cmdline "$GCON quiet" "$@"; }
  o1=$(alarm 20 ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --control "$t/notes" < /dev/null 2>&1 | head -3)
  ( (slp 40) | vm --control "$t/c.sock" > "$t/a.log" 2>&1 & )
  for _ in $(seq $((40 * SLOW))); do [ -S "$t/c.sock" ] && break; sleep 0.5; done
  o2=$(alarm 20 ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --control "$t/c.sock" < /dev/null 2>&1 | head -3)
  s2=$(echo status | nc -U "$t/c.sock" 2>/dev/null | head -1)
  pkill -9 -f -- "--control $t/c.sock"; sleep 1
  ( (slp 40) | vm --control "$t/c.sock" > "$t/b.log" 2>&1 & )
  s3=""; for _ in $(seq $((40 * SLOW))); do s3=$(echo status | nc -U "$t/c.sock" 2>/dev/null | head -1); [ -n "$s3" ] && break; sleep 0.5; done
  echo quit | nc -U "$t/c.sock" >/dev/null 2>&1
  o4=$(alarm 20 ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --lan "$t/lan,ip=10.0.3.11/24" < /dev/null 2>&1 | head -3)
  grep -q "is not a socket" <<<"$o1" && [ "$(cat "$t/notes")" = keep ] && grep -q "a running VMM listens there" <<<"$o2" && [ -n "$s2" ] && [ -n "$s3" ] && grep -q "cannot join the LAN" <<<"$o4" \
    && grn "ok: listening paths: a file is kept, a live socket refused, a dead one replaced; an open LAN directory refused" \
    || { red "failed: listening paths"; printf '%s\n' "file: $o1" "live: $o2 ($s2)" "dead: $s3" "lan: $o4"; fail=1; }
  # a socket path longer than the address holds is refused by Bend, saying so
  long=$(mktemp -d)/$(printf 'x%.0s' $(seq 1 120)).sock
  o5=$(./out/bend-vmm --kernel $LK --initrd $LI --control "$long" < /dev/null 2>&1)
  grep -q "the path is too long for a socket" <<<"$o5" && grn "ok: a socket path too long for the address is refused, saying so" || { red "failed: long socket path"; tail -2 <<<"$o5"; fail=1; }
  rm -rf "$(dirname "$long")"
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5a. disk snapshots: memory and disk go back together, to any snapshot"
  # (src/vmm/disksnap.bend) marks A, B, C on the disk with snapshots between;
  # restoring s1, s2, s1 reads A, B, A; a snapshot over s1 replaces its copies
  t=$(mktemp -d)
  out=$(python3 scripts/disksnap-test.py ./out/bend-vmm "$t" "$SLOW" 2>&1)
  if [ $? = 0 ]; then grn "ok: disk snapshots (restore s1, s2, s1 again: each its own disk; a snapshot over s1 replaces its copies)"; else red "failed: disk snapshots"; grep -v '^ok:' <<<"$out" | tail -5; fail=1; fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5g. VM folders and named snapshots (bend-vmm create, run, snapshot, restore, ...)"
  t=$(mktemp -d)
  out=$(python3 scripts/vmdir-test.py ./out/bend-vmm "$t" "$SLOW" 2>&1)
  if [ $? = 0 ]; then grn "ok: VM folders: create, run, status, snapshot (named and timed), snapshots, restore with an undo, a stopped VM's disks, snapshot-rm, prune, ctl ($(grep -c '^ok:' <<<"$out") checks)"; else red "failed: VM folders"; grep -v '^ok:' <<<"$out" | tail -8; fail=1; fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5h. memory give-back: virtio-balloon (on by default; --balloon off)"
  t=$(mktemp -d)
  frag=0; arm && frag=1
  out=$(BALLOON_KERNEL=$GIMG BALLOON_INITRD=$GI BALLOON_CONSOLE=$GCON BALLOON_SNAPSHOTS=1 BALLOON_FRAG=$frag python3 scripts/balloon-test.py ./out/bend-vmm "$t" "$SLOW" 2>&1)
  if [ $? = 0 ]; then grn "ok: balloon: $(grep -o 'boot: freeing 1 GiB.*MiB)' <<<"$out" | sed 's/boot: //'); again after a restore; the host sees the guest's data; $(grep -o 'inflating gives.*MiB)' <<<"$out"), balloon 0 gives it back"; else red "failed: balloon"; grep -v '^ok:' <<<"$out" | tail -6; fail=1; fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5i. incremental snapshots: RAM maps the last one; the next writes what changed"
  t=$(mktemp -d)
  out=$(python3 scripts/snapshot-test.py ./out/bend-vmm "$t" "$SLOW" 2>&1)
  if [ $? = 0 ]; then grn "ok: incremental snapshots ($(grep -c '^ok:' <<<"$out") checks: $(grep -o 'footprint [0-9]* -> [0-9]* MiB' <<<"$out"), $(grep -o 's2 holds only what changed ([0-9]* MiB' <<<"$out" | sed 's/.*(//') for s2; restores of s2 and s1, and snapshots of each)"
  else red "failed: incremental snapshots"; grep -v '^ok:' <<<"$out" | tail -6; fail=1; fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5b. LAN: two VMs on one segment (--lan)"
  # B listens on TCP 6443 and UDP 8472 (VXLAN's port); A takes its address
  # by DHCP from its own VMM, pings B (ARP broadcast, then unicast), sends
  # 16 MiB over TCP and a datagram over UDP. NAT egress (eth0) is unchanged.
  t=$(mktemp -d); lan=$t/lan
  ( (slp 4; printf 'ip link set eth1 up; udhcpc -i eth1 -n -q -t 5 >/dev/null 2>&1; nc -l -p 6443 > /tmp/got & nc -u -l -p 8472 > /tmp/u &\n'; slp 30; printf 'echo B-GOT $(wc -c < /tmp/got) $(cat /tmp/u)\n'; slp 3; printf 'poweroff -f\n'; slp 2) \
    | ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --lan "$lan,ip=10.0.3.12/24" --cmdline "$GCON quiet" > "$t/b.log" 2>&1 & )
  slp 2
  out=$(drive 60 "busybox shell" 'ip link set eth1 up; udhcpc -i eth1 -n -q -t 5 2>&1 | grep -o "lease of [0-9.]*"; sleep 3; ping -c 2 10.0.3.12 | grep -o "2 packets received"; dd if=/dev/zero bs=1M count=16 2>/dev/null | nc -w 2 10.0.3.12 6443; echo vxlan-ok | nc -u -w1 10.0.3.12 8472; echo LAN-DONE\n' "LAN-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --lan "$lan,ip=10.0.3.11/24" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  for _ in $(seq $((60 * SLOW))); do grep -aq "stopped" "$t/b.log" 2>/dev/null && break; sleep 1; done
  grep -q "lease of 10.0.3.11" <<<"$out" && grep -q "2 packets received" <<<"$out" && grep -aq "B-GOT 16777216 vxlan-ok" "$t/b.log" && [ -z "$(ls "$lan")" ] \
    && grn "ok: two VMs on a LAN (DHCP from the VMM, ping, 16 MiB TCP, UDP 8472; sockets gone after)" || { red "failed: LAN"; tail -5 <<<"$out"; tr -d '\r' < "$t/b.log" | grep -a "B-GOT\|stopped" | tail -3; ls "$lan"; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5c. limits on what a guest writes to the host: share quota, console log"
  # a 1 MiB quota with 100 KiB already there: 300 KiB fits, 700 KiB stops
  # at the quota (ENOSPC), and room freed by rm is usable again; the console
  # goes to a log that rotates at 16 KiB, not to stdout
  t=$(mktemp -d); mkdir "$t/sh"; dd if=/dev/zero of="$t/sh/existing" bs=1k count=100 2>/dev/null
  # (the console goes to the log, so the input is timed rather than driven)
  ( (slp 6; printf 'cd /mnt/share; dd if=/dev/zero of=a bs=1k count=300 2>/dev/null; dd if=/dev/zero of=b bs=1k count=700 2>&1 | grep -c "No space left"; rm a; dd if=/dev/zero of=c bs=1k count=200 2>/dev/null && echo C-OK; i=0; while [ $i -lt 400 ]; do echo line-$i-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx; i=$((i+1)); done; sleep 1; echo LIM-DONE\n'; slp 10; printf 'poweroff -f\n'; slp 2) \
    | alarm 60 ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --share "$t/sh,quota=1M" --console-log "$t/console.log,max=16K,keep=2" --cmdline "$GCON quiet" > "$t/stdout" 2>&1 )
  out=$(cat "$t/stdout")
  # (wc -c, not stat: GNU stat -f is about the file system)
  b=$(wc -c < "$t/sh/b" | tr -d ' '); c=$(wc -c < "$t/sh/c" | tr -d ' ')
  [ "$b" -lt 716800 ] && [ "$b" -gt 524288 ] && [ "$c" = 204800 ] && [ -f "$t/console.log.1" ] && [ ! -e "$t/console.log.3" ] && ! grep -q "LIM-DONE" <<<"$out" && cat "$t"/console.log* | grep -aq "LIM-DONE" \
    && grn "ok: share quota stops a write at 1 MiB (b: $b bytes) and frees with rm; the console log rotates, keeping 2" || { red "failed: limits (b $b, c $c)"; ls -la "$t"; tail -3 <<<"$out"; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5d. NAT faults: a slow host reader, a connection reset midway"
  # 16 MiB to a host program that reads 16 KiB every 10 ms: every byte
  # arrives, and the NAT holds the guest back (src/net/flush.bend: blocked
  # past 4 MiB pending) instead of buffering it, so the VMM's memory grows
  # by less than 24 MiB. Then a host program that resets the connection
  # after 1 MiB: the guest's sender gets an error, and the next connection
  # works.
  t=$(mktemp -d); sport=$((20000 + RANDOM % 20000)); dport=$((sport + 1))
  python3 scripts/netfault.py slow "$sport" 16777216 "$t/slow" & slow=$!
  python3 scripts/netfault.py drop "$dport" 1048576 "$t/drop" & drop=$!
  slp 1
  ( peak=0; base=0; while :; do
      p=$(pgrep -f '^./out/bend-vmm .*bendnetfault' | head -1); [ -n "$p" ] || { sleep 0.2; continue; }
      # (KiB; Linux: /proc, as a minimal ps may not take -o)
      if [ -r "/proc/$p/status" ]; then r=$(awk '/^VmRSS:/ {print $2}' "/proc/$p/status" 2>/dev/null)
      else r=$(ps -o rss= -p "$p" 2>/dev/null | tr -d ' '); fi
      [ -n "$r" ] || break
      [ -f "$t/slow.start" ] && [ "$base" = 0 ] && base=$r
      [ "$r" -gt "$peak" ] && peak=$r
      echo "$base $peak" > "$t/rss"; sleep 0.2
    done ) & mon=$!
  out=$(drive 150 "busybox shell" "head -c 16777216 /dev/zero | nc 10.0.2.2 $sport; echo SLOW-DONE\n" "SLOW-DONE" "head -c 8388608 /dev/zero | nc 10.0.2.2 $dport; echo DROP-EXIT-\$?\n" "DROP-EXIT" "head -c 1048576 /dev/zero | nc 10.0.2.2 $dport; echo DROP-DONE\n" "DROP-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 512 --cpus 2 --kernel $GIMG --initrd $GI --cmdline "$GCON quiet bendnetfault" 2>&1 | tr -d '\r')
  kill $mon $slow $drop 2>/dev/null; wait $slow $drop 2>/dev/null
  read -r base peak < "$t/rss" 2>/dev/null || { base=0; peak=0; }
  grow=$(( (peak - base) / 1024 ))
  [ "$(cat "$t/slow" 2>/dev/null)" = 16777216 ] && [ "$base" -gt 0 ] && [ "$grow" -lt 24 ] \
    && grn "ok: a slow host reader gets every byte; the VMM grew by $grow MiB (held back, not buffered)" \
    || { red "failed: slow host reader (got $(cat "$t/slow" 2>/dev/null), grew $grow MiB)"; grep -a "SLOW\|nc:" <<<"$out" | tail -3
         echo "  (base $base peak $peak KiB; pgrep: $(pgrep -fc 'out/bend-vmm' 2>&1); /proc/self/status: $(head -1 /proc/self/status 2>&1))"; fail=1; }
  [ "$(cat "$t/drop" 2>/dev/null)" = "dropped 1048576" ] && grep -aq "DROP-EXIT-" <<<"$out" && grep -aq "DROP-DONE" <<<"$out" \
    && grn "ok: a connection reset midway ends the guest's sender; the next connection works" \
    || { red "failed: connection reset ($(cat "$t/drop" 2>/dev/null))"; grep -a "DROP\|nc:" <<<"$out" | tail -3; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5e. Bend's host choices: the share's open-file slots, UDP flows"
  # 20 files read twice through 16 slots (Bend picks each eviction,
  # src/host/fdcache.bend), a file renamed over one held open (the rename
  # empties the share's slots: the next read sees the new file), and DNS
  # through three guest ports and back to the first (Bend picks the flow,
  # Udp.find)
  t=$(mktemp -d); mkdir "$t/sh"
  for i in $(seq 1 20); do echo "file-$i" > "$t/sh/f$i"; done; echo NEW-CONTENT > "$t/sh/new"
  cmd='cd /mnt/share; ok=0; for r in 1 2; do for i in $(seq 1 20); do [ "$(cat f$i)" = "file-$i" ] && ok=$((ok+1)); done; done; echo FILES-$ok; cat f1 >/dev/null; mv new f1; echo RENAMED-$(cat f1); for p in 1 2 3 1 1; do nslookup example.com >/dev/null 2>&1 && echo DNS-OK; done; echo P9U-DONE\n'
  out=$(drive 120 "busybox shell" "mkdir -p /mnt/share; mount -t 9p -o trans=virtio,version=9p2000.L share /mnt/share; $cmd" "P9U-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --share "$t/sh" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  grep -aq "^FILES-40" <<<"$out" && grep -aq "^RENAMED-NEW-CONTENT" <<<"$out" && grn "ok: 20 files through 16 slots read back, a rename drops the old file" || { red "failed: share slots"; grep -a "FILES\|RENAMED\|mount" <<<"$out" | tail -3; fail=1; }
  [ "$(grep -ac '^DNS-OK' <<<"$out")" -ge 4 ] && grn "ok: DNS over the NAT's UDP flows ($(grep -ac '^DNS-OK' <<<"$out") of 5)" || { red "failed: UDP flows (DNS)"; grep -a "DNS\|nslookup" <<<"$out" | tail -3; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5n. two shares, one read-only (--share DIR,tag=NAME,ro)"
  # The guest mounts the read-only share by its tag and tries every kind of
  # change: each fails with EROFS (src/fs/readonly.bend), the host's files
  # stay as they were, and the writable share beside it still takes writes.
  t=$(mktemp -d); mkdir -p "$t/rw" "$t/ro/d"; echo LAYER-DATA > "$t/ro/d/f"
  cmd='mkdir -p /mnt/l; mount -t 9p -o trans=virtio,version=9p2000.L layers /mnt/l; echo READ-$(cat /mnt/l/d/f); n=0; echo x > /mnt/l/d/f || n=$((n+1)); echo y > /mnt/l/new || n=$((n+1)); mkdir /mnt/l/nd || n=$((n+1)); rm /mnt/l/d/f || n=$((n+1)); mv /mnt/l/d/f /mnt/l/g || n=$((n+1)); chmod 777 /mnt/l/d/f || n=$((n+1)); ln -s /etc /mnt/l/s || n=$((n+1)); sh -c ": > /mnt/l/d/f" || n=$((n+1)); echo REFUSED-$n; echo ok > /mnt/share/rwfile && echo RW-OK; echo RO-""DONE\n'
  out=$(drive 60 "busybox shell" "$cmd" "RO-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --share "$t/rw" --share "$t/ro,tag=layers,ro" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  grep -aq "^READ-LAYER-DATA" <<<"$out" && grep -aq "^REFUSED-8" <<<"$out" && grep -aq "^RW-OK" <<<"$out" && [ "$(cat "$t/ro/d/f")" = LAYER-DATA ] && [ "$(ls "$t/ro")" = d ] && [ "$(ls "$t/ro/d")" = f ] && [ "$(cat "$t/rw/rwfile")" = ok ] \
    && grn "ok: a read-only share refuses every change (8 of 8, EROFS), a writable one beside it takes writes" \
    || { red "failed: read-only share"; grep -a "READ-\|REFUSED-\|RW-\|Read-only" <<<"$out" | tail -6; ls -R "$t/ro"; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5o. Linux metadata on a share (--share DIR,meta): records, whiteouts, an opaque dir, overlayfs"
  # l2's .bend-meta (src/fs/meta.bend) names its entries, owners, modes,
  # a 0:0 char device (an overlayfs whiteout) and an opaque directory
  # (trusted.overlay.opaque); host names differ from guest ones, and a host
  # file without a record never shows. overlayfs over l2 and l1 then hides
  # what the whiteout and the opaque directory say.
  t=$(mktemp -d); mkdir -p "$t/l1/sub" "$t/l2/sub_h"
  echo keep > "$t/l1/keep"; echo gone > "$t/l1/gone"; echo lower-sub > "$t/l1/sub/old"
  echo UPPER-MAKE > "$t/l2/Makefile"; echo other-make > "$t/l2/makefile_2"; : > "$t/l2/wh1"; echo secret > "$t/l2/secret"; echo new-sub > "$t/l2/sub_h/new"
  printf 'bend-meta 1\nname=Makefile type=f mode=4755 uid=0 gid=0 mtime=1700000000.5\nname=makefile host=makefile_2 type=f mode=644 uid=1000 gid=1000\nname=gone host=wh1 type=c rdev=0,0 mode=0\nname=sub host=sub_h type=d mode=755 xattr.trusted.overlay.opaque=79\n' > "$t/l2/.bend-meta"
  cmd='mkdir -p /mnt/a /mnt/b /mnt/o /mnt/u; mount -t 9p -o trans=virtio,version=9p2000.L l1 /mnt/a; mount -t 9p -o trans=virtio,version=9p2000.L l2 /mnt/b; echo LS-$(ls /mnt/b | tr "\\n" " "); stat -c "ST-%n-%u:%g-%a-%F-%t,%T-%Y" /mnt/b/Makefile /mnt/b/makefile /mnt/b/gone; echo LOW-$(cat /mnt/b/makefile); cat /mnt/b/secret 2>/dev/null || echo NO-SECRET; mount -t tmpfs t /mnt/u; mkdir /mnt/u/up /mnt/u/wk; mount -t overlay ov -o lowerdir=/mnt/b:/mnt/a,upperdir=/mnt/u/up,workdir=/mnt/u/wk /mnt/o; echo OVLS-$(ls /mnt/o | tr "\\n" " "); echo SUB-$(ls /mnt/o/sub | tr "\\n" " "); echo MK-""DONE\n'
  out=$(drive 60 "busybox shell" "$cmd" "MK-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --share "$t/l1,tag=l1,ro" --share "$t/l2,tag=l2,meta" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  grep -aq "^LS-Makefile gone makefile sub" <<<"$out" && grep -aq "^ST-/mnt/b/Makefile-0:0-4755-regular file-0,0-1700000000" <<<"$out" \
    && grep -aq "^ST-/mnt/b/makefile-1000:1000-644-regular file" <<<"$out" && grep -aq "^ST-/mnt/b/gone-.*-character special file-0,0" <<<"$out" \
    && grep -aq "^LOW-other-make" <<<"$out" && grep -aq "^NO-SECRET" <<<"$out" && grep -aq "^OVLS-Makefile keep makefile sub" <<<"$out" && grep -aqx "SUB-new *" <<<"$out" \
    && grn "ok: a meta share shows its records (owners, modes, a whiteout, host names apart), and overlayfs honours the whiteout and the opaque dir" \
    || { red "failed: meta share"; grep -a "^LS-\|^ST-\|^LOW-\|SECRET\|^OVLS-\|^SUB-\|overlay" <<<"$out" | tail -10; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5p. more than 4096 files cached at once (cache=loose): no EMFILE"
  # With cache=loose the guest's 9p client keeps a fid for every cached
  # dentry; a share's fid table holds 65536 (src/fs/p9.bend P9.max_fids,
  # once 4096: bend-vk8s's overlayfs layers got EMFILE). 6000 files read
  # in one go, then a new open still works.
  t=$(mktemp -d); mkdir -p "$t/sh/d"
  ( cd "$t/sh/d" && for i in $(seq 6000); do echo "$i" > "f$i"; done ); echo LAST-OK > "$t/sh/last"
  cmd='mkdir -p /mnt/s; mount -t 9p -o trans=virtio,version=9p2000.L,cache=loose sh /mnt/s; cd /mnt/s/d; echo N-$(cat f* | wc -l); echo E-$(cat f1 f6000 2>&1 | tr "\\n" " "); cat /mnt/s/last; echo FD-""DONE\n'
  out=$(drive 120 "busybox shell" "$cmd" "FD-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 512 --kernel $GIMG --initrd $GI --share "$t/sh,tag=sh" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  grep -aq "^N-6000" <<<"$out" && grep -aq "^E-1 6000" <<<"$out" && grep -aq "^LAST-OK" <<<"$out" \
    && grn "ok: 6000 files cached at once over 9p (cache=loose), and a new open after them" \
    || { red "failed: many cached files on a share"; grep -a "^N-\|^E-\|LAST\|rror" <<<"$out" | tail -6; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5q. an inode cap on a share (--share DIR,inodes=N): no host inode exhaustion"
  # src/fs/quota.bend: the share holds 3 entries (a, d, d/b); with
  # inodes=20 the guest makes 17 more (files, a directory, a symlink), the
  # next fails with ENOSPC, a remove frees one, and one more create fits.
  t=$(mktemp -d); mkdir -p "$t/sh/d"; echo a > "$t/sh/a"; echo b > "$t/sh/d/b"
  cmd='mkdir -p /mnt/s; mount -t 9p -o trans=virtio,version=9p2000.L sh /mnt/s; cd /mnt/s; mkdir x; ln -s a l; i=0; while [ $i -lt 40 ] && touch f$i 2>/tmp/e; do i=$((i + 1)); done; echo MADE-$i; cat /tmp/e; touch g 2>/dev/null && echo G-YES || echo G-NO; rm f0; touch h && echo H-YES; touch k 2>/dev/null && echo K-YES || echo K-NO; echo IN-""DONE\n'
  out=$(drive 60 "busybox shell" "$cmd" "IN-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --share "$t/sh,tag=sh,inodes=20" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  n=$(find "$t/sh" -mindepth 1 | wc -l | tr -d ' ')
  grep -aq "^MADE-15" <<<"$out" && grep -aq "No space left on device" <<<"$out" && grep -aq "^G-NO" <<<"$out" && grep -aq "^H-YES" <<<"$out" && grep -aq "^K-NO" <<<"$out" && [ "$n" = 20 ] \
    && grn "ok: an inode cap: 20 entries (files, a directory, a symlink), the next create ENOSPC, a remove frees one" \
    || { red "failed: inode cap (host holds $n entries, want 20)"; grep -a "^MADE-\|space\|^G-\|^H-\|^K-" <<<"$out" | tail -6; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ] && [ "$host" = Darwin-arm64 ]; then
  echo "== 5t. a device's interrupt goes to the vCPU that issued the request (src/arm64/irqroute.bend)"
  # A 9p read pinned to vCPU 1 (4 KiB a request): its completions are taken
  # on CPU 1, not sent to vCPU 0 and passed on by IPI (about 85 us each on
  # Hypervisor.framework). KVM keeps the guest's routing (no check there).
  t=$(mktemp -d); mkdir -p "$t/sh"; head -c 4194304 /dev/urandom > "$t/sh/f"
  sum=$( (md5sum "$t/sh/f" 2>/dev/null || md5 -r "$t/sh/f") | cut -d' ' -f1)
  cmd='mkdir -p /mnt/s; mount -t 9p -o trans=virtio,version=9p2000.L,msize=524288 sh /mnt/s; d=$(basename $(dirname $(grep -l . /sys/bus/virtio/drivers/9pnet_virtio/*/mount_tag))); set -- $(grep " $d$" /proc/interrupts); a=$3; /bin/bench on 1 /bin/md5sum /mnt/s/f; set -- $(grep " $d$" /proc/interrupts); echo CPU1-IRQS-$(($3 - a)); echo RT-""DONE\n'
  out=$(drive 60 "busybox shell" "$cmd" "RT-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --cpus 2 --kernel $GIMG --initrd $GI --share "$t/sh,tag=sh" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  n=$(grep -ao "^CPU1-IRQS-[0-9]*" <<<"$out" | cut -d- -f3)
  grep -aq "^$sum " <<<"$out" && [ "${n:-0}" -ge 900 ] \
    && grn "ok: a 4 MiB 9p read on vCPU 1 reads back intact and takes its $n interrupts on CPU 1" \
    || { red "failed: interrupt routing (CPU 1 took ${n:-no} interrupts; want 900 or more)"; grep -a "CPU1-\|md5\|/mnt/s" <<<"$out" | tail -4; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5u. a pack disk (--pack NAME; pack add, pack drop, pack list): host files as one read-only disk that grows"
  # scripts/pack-test.py lists the checks (src/disk/pack.bend)
  t=$(mktemp -d)
  out=$(BEND_GUEST_KERNEL=$GIMG BEND_GUEST_INITRD=$GI BEND_GUEST_CONSOLE=$GCON python3 scripts/pack-test.py ./out/bend-vmm "$t" "$SLOW" 2>&1)
  if [ $? = 0 ]; then grn "ok: a pack disk ($(grep -c '^ok: ' <<<"$out") checks: found by serial, adds read back byte for byte, zeros past a file, a read across entries, drop fails and is never reused, pack list, snapshot and restore, a changed file fails the restore)"; else red "failed: pack disk"; grep -v '^ok:' <<<"$out" | tail -6; fail=1; fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5r. host faults while a guest runs: a silent control client, a stalled console, few descriptors, signals"
  # scripts/hostfault-test.py lists the checks.
  t=$(mktemp -d)
  out=$(FAULT_KERNEL=$GIMG FAULT_INITRD=$GI FAULT_CONSOLE=$GCON python3 scripts/hostfault-test.py ./out/bend-vmm "$t" "$SLOW" 2>&1)
  grep -q "^HOSTFAULT OK" <<<"$out" \
    && grn "ok: host faults ($(grep -c '^ok: ' <<<"$out") checks: a silent control client waits out its 5 s, a stalled console keeps the VMM serving and bounded, the descriptor budget refuses past 33 connections and frees, SIGHUP powers off, SIGINT stops)" \
    || { red "failed: host faults"; grep -a "^FAILED" <<<"$out"; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5s. hibernate PATH: a paused VM's RAM moves into a file guest RAM maps"
  t=$(mktemp -d)
  out=$(BEND_GUEST_KERNEL=$GIMG BEND_GUEST_INITRD=$GI BEND_GUEST_CONSOLE=$GCON python3 scripts/hibernate-test.py ./out/bend-vmm "$t" "$SLOW" 2>&1)
  grep -q "^HIBERNATE OK" <<<"$out" \
    && grn "ok: hibernate ($(grep -a 'memory goes (' <<<"$out" | sed 's/.*(\(.*\))/\1/'), $(grep -a 'hibernate answers' <<<"$out" | sed 's/.*, \(.*\))/\1/'); again in $(grep -a 'hibernate again (' <<<"$out" | sed 's/.*(\(.*\))/\1/'); resumes intact, no file left, a snapshot after it restores, a reset after a resume boots again)" \
    || { red "failed: hibernate"; grep -a "^FAILED" <<<"$out"; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5j. a shared file the host replaces reads as the new one"
  # The guest reads d/f (the host keeps it open), then the host removes d
  # and makes it again with a new, larger f: the guest's next read is the
  # new file, not the old one's bytes under the new size (bend-vk8s's
  # report). The guest changes nothing in the share (a guest create would
  # empty the open files anyway): the host goes on its first answer.
  t=$(mktemp -d); mkdir -p "$t/sh/d"; head -c 3000000 /dev/urandom > "$t/sh/d/f"
  cmd='sleep 1; echo A-$(sha256sum /mnt/share/d/f | cut -c1-16); while [ ! -e /mnt/share/ready ]; do sleep 0.2; done; echo B-$(sha256sum /mnt/share/d/f | cut -c1-16)-$(wc -c < /mnt/share/d/f); echo R-DONE; poweroff -f'
  ( (slp 6; echo "$cmd"; slp 60) | ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --share "$t/sh" --cmdline "$GCON quiet" > "$t/log" 2>&1 & )
  for _ in $(seq $((60 * SLOW * 4))); do grep -aq "^A-[0-9a-f]" "$t/log" 2>/dev/null && break; sleep 0.25; done
  rm -rf "$t/sh/d"; mkdir "$t/sh/d"; head -c 5000000 /dev/urandom > "$t/sh/d/f"
  new=$(shasum -a 256 "$t/sh/d/f" 2>/dev/null || sha256sum "$t/sh/d/f"); new=${new:0:16}; touch "$t/sh/ready"
  for _ in $(seq $((60 * SLOW * 4))); do grep -aq "^R-DONE" "$t/log" 2>/dev/null && break; sleep 0.25; done
  grep -aq "^B-$new-5000000" "$t/log" && grn "ok: a file the host replaced reads as the new one" \
    || { red "failed: a replaced shared file (want B-$new-5000000)"; tr -d '\r' < "$t/log" | grep -a "^A-\|^B-" | tail -3; fail=1; }
  for _ in $(seq $((30 * SLOW))); do grep -aq "stopped\|power" "$t/log" 2>/dev/null && break; sleep 1; done
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5k. a FIFO and a symlink out of the share: no hang, no host file"
  # host/hvf.c's hvf_fs_run opens only regular files (O_NOFOLLOW |
  # O_NONBLOCK, then S_ISREG). The guest's kernel opens a FIFO it sees in
  # the share as its own pipe, so a cat of it waits for a writer in the
  # guest: it is killed after 2 s, and the share must keep serving. Two
  # symlinks to a host file outside the share (absolute, ../) resolve in
  # the guest's namespace, never to the host file: its marker never shows.
  # (Each marker the host waits for is typed split, "A-""B", so the echoed
  # command line does not match it.)
  t=$(mktemp -d); mkdir "$t/sh"; echo REG-OK > "$t/sh/reg"; mkfifo "$t/sh/fifo"
  secret="HOST-SECRET-$RANDOM$RANDOM"; echo "$secret" > "$t/secret"; ln -s "$t/secret" "$t/sh/out"; ln -s ../secret "$t/sh/up"
  cmd='cd /mnt/share; echo FIFO-TYPE-$(ls -l fifo | cut -c1); cat fifo > /tmp/f 2>&1 & p=$!; sleep 2; if kill $p 2>/dev/null; then echo FIFO-WAITED; else echo FIFO-FAILED $(cat /tmp/f); fi; echo FIFO-AFTER-$(cat reg); readlink out; readlink up; cat out up 2>&1; dd if=out bs=1 count=64 2>&1; ls /mnt/share; echo LINK-AFTER-$(cat reg); echo FL-""DONE'
  s0=$SECONDS
  out=$(drive 60 "busybox shell" "$cmd\n" "FL-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --share "$t/sh" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  fifo=$(grep -ao "^FIFO-WAITED\|^FIFO-FAILED.*" <<<"$out" | head -1); ftype=$(grep -ao "^FIFO-TYPE-." <<<"$out" | head -1)
  [ -n "$ftype" ] && [ -n "$fifo" ] && grep -aq "^FIFO-AFTER-REG-OK" <<<"$out" \
    && grn "ok: a FIFO in the share (ls: ${ftype#FIFO-TYPE-}; $fifo) leaves the share serving: a regular file reads after it" \
    || { red "failed: a FIFO in the share"; grep -a "FIFO" <<<"$out" | tail -4; fail=1; }
  grep -aq "^LINK-AFTER-REG-OK" <<<"$out" && grep -aq "^FL-DONE" <<<"$out" && ! grep -aq "$secret" <<<"$out" \
    && grn "ok: symlinks out of the share never read the host file ($((SECONDS - s0)) s for the step)" \
    || { red "failed: symlinks out of the share"; grep -a "SECRET\|LINK\|out\|up" <<<"$out" | tail -6; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5l. UDP flow expiry: a flow idle past udp_idle closes its host socket"
  # src/net/limits.bend: udp_idle is 60 s (Lim.default; there is no knob),
  # Udp.idle (src/net/udpflow.bend) closes the flow. Three DNS lookups open
  # three flows, one host socket each; the guest then sends nothing until
  # the VMM's UDP sockets are back to where they were before (counted in
  # /proc on Linux, by lsof on macOS), and a lookup after that still works.
  if [ "$SLOW" -ge 4 ]; then echo "skipped: a 60 s idle wait (an emulated CPU, CHECK_SLOW=$SLOW)"; else
  t=$(mktemp -d); mkdir "$t/sh"
  # udpsocks <pid>: the number of UDP sockets the process holds
  udpsocks() {
    if [ -d "/proc/$1/fd" ]; then
      awk 'FNR > 1 {print $10}' "/proc/$1/net/udp" "/proc/$1/net/udp6" 2>/dev/null | sort -u > "$t/udpino"
      ls -l "/proc/$1/fd" 2>/dev/null | sed -n 's/.*socket:\[\([0-9]*\)\].*/\1/p' | grep -cxFf "$t/udpino"
    else
      lsof -a -n -P -p "$1" -i UDP 2>/dev/null | tail -n +2 | wc -l | tr -d ' '
    fi
  }
  cmd='echo UDP-""READY; while [ ! -e /mnt/share/go1 ]; do sleep 0.2; done; for i in 1 2 3; do nslookup example.com >/dev/null 2>&1 && echo UDP-DNS-OK; done; echo UDP-""OPEN; while [ ! -e /mnt/share/go2 ]; do sleep 0.5; done; nslookup example.com >/dev/null 2>&1 && echo UDP-AGAIN-OK; echo UDP-""DONE'
  s0=$SECONDS
  drive 150 "busybox shell" "$cmd\n" "UDP-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --share "$t/sh" --cmdline "$GCON quiet bendudpidle" > "$t/log" 2>&1 & vm=$!
  waitlog "$t/log" "UDP-READY" 60; p=$(pgrep -f '^./out/bend-vmm .*bendudpidle' | head -1)
  base=-1; open=-1; now=-1; first=-1; gone=-1
  if [ -n "$p" ]; then
    base=$(udpsocks "$p"); touch "$t/sh/go1"
    waitlog "$t/log" "UDP-OPEN" 60; t0=$SECONDS; open=$(udpsocks "$p")
    while [ $((SECONDS - t0)) -lt 90 ]; do
      now=$(udpsocks "$p"); [ "$first" = -1 ] && [ "$now" -lt "$open" ] && first=$((SECONDS - t0))
      [ "$now" -le "$base" ] && { gone=$((SECONDS - t0)); break; }
      sleep 1
    done
  fi
  touch "$t/sh/go2"; wait $vm; out=$(tr -d '\r' < "$t/log")
  dns=$(grep -ac '^UDP-DNS-OK' <<<"$out")
  [ "$dns" -ge 2 ] && [ "$open" -gt "$base" ] && [ "$gone" -ge 50 ] && [ "$first" -ge 50 ] \
    && grn "ok: $((open - base)) idle UDP flows close their host sockets after ${first}-${gone} s (udp_idle 60 s)" \
    || { red "failed: UDP flow expiry (pid ${p:-none}, sockets: before $base, open $open, last $now; first closed at $first s, all at $gone s; $dns lookups)"; grep -a "UDP-\|nslookup" <<<"$out" | tail -4; fail=1; }
  grep -aq "^UDP-AGAIN-OK" <<<"$out" && grep -aq "^UDP-DONE" <<<"$out" \
    && grn "ok: a lookup after the flows closed opens a new one ($((SECONDS - s0)) s for the step)" \
    || { red "failed: a lookup after UDP flow expiry"; grep -a "UDP-" <<<"$out" | tail -4; fail=1; }
  rm -rf "$t"
  fi
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 5m. network and disk at once: 64 MiB over the NAT while 64 MiB goes to a disk and back"
  # The guest sends 64 MiB to a host listener (nc through the NAT, as 5d)
  # and, at the same time, writes 64 MiB of random bytes to a scratch
  # --disk (virtio-blk) and reads them back past its page cache. The host
  # counts the bytes it got, and the image holds what the guest wrote.
  if [ "$SLOW" -ge 4 ]; then echo "skipped: 128 MiB through an emulated CPU (CHECK_SLOW=$SLOW)"; else
  t=$(mktemp -d); port=$((20000 + RANDOM % 20000))
  dd if=/dev/zero of="$t/scratch.img" bs=1048576 count=0 seek=80 2>/dev/null
  python3 scripts/netfault.py sink "$port" 67108864 "$t/net" & sink=$!
  slp 1
  cmd='head -c 67108864 /dev/urandom > /tmp/src; echo SRC-$(sha256sum < /tmp/src | cut -c1-16); (head -c 67108864 /dev/zero | nc 10.0.2.2 '$port'; echo NET-EXIT-$?) > /tmp/net 2>&1 & dd if=/tmp/src of=/dev/vda bs=1M conv=fsync 2>/dev/null; echo 3 > /proc/sys/vm/drop_caches; echo DISK-$(head -c 67108864 /dev/vda | sha256sum | cut -c1-16); wait; cat /tmp/net; echo LOAD-""DONE'
  s0=$SECONDS
  out=$(drive 120 "busybox shell" "$cmd\n" "LOAD-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 512 --cpus 2 --kernel $GIMG --initrd $GI --disk "$t/scratch.img" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  kill $sink 2>/dev/null; wait $sink 2>/dev/null
  src=$(grep -ao '^SRC-[0-9a-f]\{16\}' <<<"$out" | head -1); src=${src#SRC-}
  img=$(head -c 67108864 "$t/scratch.img" | { shasum -a 256 2>/dev/null || sha256sum; }); img=${img:0:16}
  [ "$(cat "$t/net" 2>/dev/null)" = 67108864 ] && grep -aq "^NET-EXIT-" <<<"$out" \
    && [ -n "$src" ] && grep -aq "^DISK-$src" <<<"$out" && [ "$img" = "$src" ] && grep -aq "^LOAD-DONE" <<<"$out" \
    && grn "ok: 64 MiB over the NAT and 64 MiB to a disk and back at once, every byte ($((SECONDS - s0)) s)" \
    || { red "failed: network and disk at once (host got $(cat "$t/net" 2>/dev/null), src $src, image $img)"; grep -a "SRC-\|DISK-\|NET-\|nc:\|LOAD-" <<<"$out" | tail -5; fail=1; }
  rm -rf "$t"
  fi
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ] && arm; then
  echo "== 6. display: framebuffer, virtio keyboard and tablet"
  t=$(mktemp -d); sock=$t/vm.sock
  ( (slp 40) | alarm 40 ./out/bend-vmm --mem 512 --cpus 2 --kernel $GZ --initrd $GI --control "$sock" --display 640x480,headless --cmdline "$GCON quiet" > "$t/run.log" 2>&1 & )
  slp 7
  # typed on tty1 (the framebuffer console) through the virtio keyboard
  printf '%s\n' 'type echo KEYS-$((6*7)) > /dev/ttyAMA0\n' | nc -U "$sock" >/dev/null; slp 1
  printf '%s\n' 'type dd if=/dev/input/event1 bs=24 count=3 2>/dev/null | hexdump -C > /dev/ttyAMA0 &\n' | nc -U "$sock" >/dev/null; slp 1
  [ "$(printf 'pointer 12345 32767\n' | nc -U "$sock")" = moved ] || { red "failed: pointer command"; fail=1; }
  slp 1
  [ "$(echo "screendump $t/s.ppm" | nc -U "$sock")" = saved ] && [ "$(head -c 15 "$t/s.ppm" | tr '\n' ' ')" = "P6 640 480 255 " ] && grn "ok: screendump (640x480)" || { red "failed: screendump"; fail=1; }
  echo quit | nc -U "$sock" >/dev/null; slp 1
  log=$(tr -d '\r' < "$t/run.log")
  grep -q "KEYS-42" <<<"$log" && grn "ok: virtio keyboard (typed into the framebuffer console)" || { red "failed: virtio keyboard"; tail -5 <<<"$log"; fail=1; }
  grep -q "03 00 00 00 39 30 00 00" <<<"$log" && grep -q "03 00 01 00 ff 7f 00 00" <<<"$log" && grn "ok: virtio tablet (ABS_X 12345, ABS_Y 32767)" || { red "failed: virtio tablet"; tail -5 <<<"$log"; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ] && arm; then
  echo "== 7. UEFI: firmware, an ISO, EFI variables"
  scripts/uefi-assets.sh >/dev/null
  t=$(mktemp -d); cp out/uefi/vars.fd "$t/vars.fd"
  efivar=/sys/firmware/efi/efivars/BendTest-12345678-1234-1234-1234-123456789abc
  # drive.py turns \\ into \ and \n into Enter: the guest's printf gets \007.
  set_var='printf "\\007\\000\\000\\000bend-ok" > '"$efivar"'; echo SET-$((6*7)); reboot\n'
  get_var='tail -c 7 '"$efivar"'; echo; echo AFTER-REBOOT; poweroff\n'
  out=$(drive 300 "login:" 'root\n' "~# " "$set_var" "login:" 'root\n' "~# " "$get_var" -- \
    ./out/bend-vmm --firmware out/uefi/code.fd --vars "$t/vars.fd" --mem 1024 --cpus 2 --disk out/uefi/alpine.iso:ro 2>&1 | tr -d '\r')
  grep -q "Welcome to Alpine" <<<"$out" && grn "ok: UEFI boots the Alpine ISO (edk2, GRUB, Linux $(grep -ao 'Linux [0-9][^ ]*' <<<"$out" | head -1 | cut -d' ' -f2))" || { red "failed: UEFI boot"; tail -5 <<<"$out"; fail=1; }
  grep -q "SET-42" <<<"$out" && [ "$(grep -c 'Welcome to Alpine Linux' <<<"$out")" = 2 ] && grn "ok: UEFI reboot" || { red "failed: UEFI reboot"; grep -a -v sysreg <<<"$out" | tail -15; fail=1; }
  grep -B1 "AFTER-REBOOT" <<<"$out" | grep -q "^bend-ok" && grep -q "bend-ok" "$t/vars.fd" && grn "ok: EFI variable persists (flash, --vars)" || { red "failed: EFI variable"; grep -a -B2 AFTER-REBOOT <<<"$out"; fail=1; }
  grep -q "reboot: Power down" <<<"$out" && grn "ok: UEFI power off" || { red "failed: UEFI power off"; fail=1; }
  # The ISO's kernel booted directly (--kernel): an EFI zboot image, its gzip
  # payload inflated (src/boot/image.bend, Image.zboot), with its gzip
  # initramfs handed to the kernel as it is.
  if command -v bsdtar >/dev/null && bsdtar -xf out/uefi/alpine.iso -C "$t" boot/vmlinuz-virt boot/initramfs-virt 2>/dev/null; then
    out=$( (alarm 30 ./out/bend-vmm --mem 1024 --kernel "$t/boot/vmlinuz-virt" --initrd "$t/boot/initramfs-virt" --cmdline "console=ttyAMA0") 2>&1 < /dev/null | tr -d '\r')
    grep -aq "Run /init as init process" <<<"$out" && grep -aq "Alpine Init" <<<"$out" \
      && grn "ok: an EFI zboot kernel boots directly (Alpine's vmlinuz-virt, $(stat -f %z "$t/boot/vmlinuz-virt" 2>/dev/null || stat -c %s "$t/boot/vmlinuz-virt") bytes, and its gzip initramfs)" \
      || { red "failed: EFI zboot kernel"; grep -a -v sysreg <<<"$out" | tail -5; fail=1; }
  else
    echo "skipped: an EFI zboot kernel (no bsdtar to take it out of the ISO)"
  fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 8. qcow2: a raw backing file, compressed clusters, writes"
  if ! command -v qemu-img >/dev/null; then
    echo "skipped: no qemu-img (it makes the images and checks what the guest wrote)"
  else
    t=$(mktemp -d)
    head -c 33554432 /dev/urandom > "$t/base.raw"
    want=$(python3 -c 'import hashlib, sys; print(hashlib.md5(open(sys.argv[1], "rb").read()).hexdigest())' "$t/base.raw")
    qemu-img create -q -f qcow2 -b base.raw -F raw "$t/over.qcow2" 32M
    qemu-img convert -q -c -O qcow2 "$t/base.raw" "$t/comp.qcow2"
    qemu-img create -q -f qcow2 "$t/fresh.qcow2" 32M
    writes='dd if=/dev/urandom of=/dev/vda bs=4096 seek=3 count=5 conv=fsync 2>/dev/null; dd if=/dev/urandom of=/dev/vda bs=1M seek=7 count=3 conv=fsync 2>/dev/null; dd if=/dev/urandom of=/dev/vdb bs=512 seek=999 count=1 conv=fsync 2>/dev/null; dd if=/dev/urandom of=/dev/vdc bs=65536 seek=100 count=40 conv=fsync 2>/dev/null'
    out=$(drive 120 "busybox shell" 'md5sum /dev/vda /dev/vdb; echo READ-DONE\n' "READ-DONE" "$writes; sync; echo 3 > /proc/sys/vm/drop_caches; md5sum /dev/vda /dev/vdb /dev/vdc; echo WRITE-DONE\n" "WRITE-DONE" 'poweroff -f\n' -- \
      ./out/bend-vmm --mem 512 --kernel $GIMG --initrd $GI --disk "$t/over.qcow2,$t/comp.qcow2,$t/fresh.qcow2" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
    sums=$(grep -E '^[0-9a-f]{32}  /dev/vd[abc]$' <<<"$out")
    [ "$(head -2 <<<"$sums" | grep -c "^$want ")" = 2 ] && grn "ok: qcow2 reads (a raw backing file; compressed clusters)" || { red "failed: qcow2 reads"; grep -a -v sysreg <<<"$out" | tail -8; fail=1; }
    after=$(tail -3 <<<"$sums")
    ok=1
    # (pairs, not a case in $(...): macOS's bash 3.2 cannot parse that)
    for df in a:over b:comp c:fresh; do
      d=${df%%:*}; f=${df#*:}
      qemu-img check -q "$t/$f.qcow2" || ok=0
      qemu-img convert -O raw "$t/$f.qcow2" "$t/$f.raw"
      got=$(python3 -c 'import hashlib, sys; print(hashlib.md5(open(sys.argv[1], "rb").read()).hexdigest())' "$t/$f.raw")
      grep -q "^$got  /dev/vd$d" <<<"$after" || ok=0
    done
    [ "$(python3 -c 'import hashlib, sys; print(hashlib.md5(open(sys.argv[1], "rb").read()).hexdigest())' "$t/base.raw")" = "$want" ] || ok=0
    [ $ok = 1 ] && grn "ok: qcow2 writes (qemu-img check passes, qemu-img reads what the guest wrote, the backing file is unchanged)" || { red "failed: qcow2 writes"; echo "$after"; fail=1; }
    # locks: a second bend-vmm cannot open an image one writes, while two
    # overlays share their backing file
    qemu-img create -q -f qcow2 -b base.raw -F raw "$t/two.qcow2" 32M
    vm() { exec ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$1" --cmdline "$GCON quiet" < /dev/null 2>&1; }
    vm "$t/over.qcow2" > /dev/null & a=$!
    vm "$t/two.qcow2" > /dev/null & b=$!
    sleep $((3 * SLOW))
    again=$(vm "$t/over.qcow2")
    kill -0 $a 2>/dev/null && kill -0 $b 2>/dev/null && grep -q "in use by another process" <<<"$again" \
      && grn "ok: image locks (a second writer is refused; overlays share a backing file)" || { red "failed: image locks"; echo "$again" | tail -3; fail=1; }
    kill $a $b 2>/dev/null; wait $a $b 2>/dev/null
    # crash consistency: the VMM killed (SIGKILL) while the guest writes all
    # over a fresh qcow2 image leaves one qemu-img checks clean (leaks
    # would be allowed, corruption not)
    qemu-img create -q -f qcow2 "$t/crash.qcow2" 64M
    ok=1
    for i in 1 2 3; do
      # a pipe, not < <(...): the CI chroot has no /dev/fd ($! is the VMM)
      # the writes start once the shell is up (boot time varies, on an
      # emulated host most of all); the kill comes 1 + i seconds into them
      (for _ in $(seq $((60 * SLOW))); do grep -aq "busybox shell" "$t/crash.log" 2>/dev/null && break; sleep 0.5; done; echo 'while :; do dd if=/dev/urandom of=/dev/vda bs=64k seek=$((RANDOM % 1000)) count=4 oflag=direct 2>/dev/null; done'; sleep $((30 * SLOW))) \
        | ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/crash.qcow2" --cmdline "$GCON quiet" > "$t/crash.log" 2>&1 & p=$!
      for _ in $(seq $((60 * SLOW))); do grep -aq "busybox shell" "$t/crash.log" 2>/dev/null && break; sleep 0.5; done
      sleep $(((1 + i) * SLOW)); kill -9 $p; wait $p 2>/dev/null; rm -f "$t/crash.log"
      qemu-img check -q "$t/crash.qcow2"; rc=$?
      [ $rc = 0 ] || [ $rc = 3 ] || ok=0
    done
    # the guest must have written: the image grew past 1 MiB
    [ $ok = 1 ] && [ "$(qemu-img info --output=json "$t/crash.qcow2" | python3 -c 'import json,sys; print(json.load(sys.stdin)["actual-size"])')" -gt 1048576 ] \
      && grn "ok: qcow2 survives SIGKILL mid-write (3 rounds, qemu-img check clean)" || { red "failed: qcow2 after SIGKILL"; qemu-img check "$t/crash.qcow2" | tail -3; fail=1; }
    # a guest cannot turn its raw disk into a qcow2 image (whose backing file
    # could name any host file): a qcow2 header at the start is refused
    dd if=/dev/zero of="$t/plain.raw" bs=1048576 count=4 2>/dev/null
    out=$(drive 60 "busybox shell" "printf 'QFI\\373\\0\\0\\0\\3' > /tmp/h; dd if=/tmp/h of=/dev/vda bs=512 count=1 conv=sync,fsync 2>&1 | tail -1; echo RAW-DONE\n" "RAW-DONE" 'poweroff -f\n' -- \
      ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/plain.raw" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
    [ "$(head -c 4 "$t/plain.raw" | od -An -tx1 | tr -d ' ')" = 00000000 ] && grn "ok: a raw disk refuses a qcow2 header" || { red "failed: raw disk took a qcow2 header"; tail -5 <<<"$out"; fail=1; }
    rm -rf "$t"
  fi
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 8b. short disk transfers: every host read or write moves at most 1000 bytes, every third is interrupted (BEND_VMM_SHORT_IO)"
  # src/host/transfer.bend decides what follows a short attempt (Host.disk_go):
  # the guest must still read every byte and write where it asked
  t=$(mktemp -d)
  head -c 8388608 /dev/urandom > "$t/d.img"
  want=$(python3 -c 'import hashlib, sys; print(hashlib.md5(open(sys.argv[1], "rb").read()).hexdigest())' "$t/d.img")
  out=$(BEND_VMM_SHORT_IO=1000 drive 120 "busybox shell" 'md5sum /dev/vda; dd if=/dev/vda of=/dev/vda bs=65536 count=32 seek=64 iflag=direct oflag=direct 2>/dev/null; sync; echo SHORT-DONE\n' "SHORT-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/d.img" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  same=$(python3 -c 'import sys; b=open(sys.argv[1], "rb").read(); print(int(b[:2097152] == b[4194304:6291456]))' "$t/d.img")
  grep -q "^$want  /dev/vda" <<<"$out" && [ "$same" = 1 ] && grn "ok: short and interrupted host transfers: the guest reads every byte and writes where it asked" || { red "failed: short disk transfers (copy $same)"; grep -a "vda\|SHORT\|error" <<<"$out" | tail -5; fail=1; }
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 8e. --disk IMG:nocache (no host page cache) and IMG:ro:nocache"
  t=$(mktemp -d)
  head -c 8388608 /dev/urandom > "$t/a.img"; cp "$t/a.img" "$t/b.img"
  want=$(python3 -c 'import hashlib, sys; print(hashlib.md5(open(sys.argv[1], "rb").read()).hexdigest())' "$t/a.img")
  # Linux: b.img out of the page cache first, to see that the guest's reads
  # (O_DIRECT) leave it out
  # (resident: the bytes of a file in the page cache, by mincore)
  resident() { python3 -c 'import ctypes, mmap, os, sys
f = open(sys.argv[1], "rb"); n = os.fstat(f.fileno()).st_size; pg = mmap.PAGESIZE
m = mmap.mmap(f.fileno(), n, access=mmap.ACCESS_COPY); v = (ctypes.c_ubyte * ((n + pg - 1) // pg))()
libc = ctypes.CDLL(None); libc.mincore.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
ok = libc.mincore(ctypes.addressof(ctypes.c_char.from_buffer(m)), n, v) == 0
print(pg * sum(1 for x in v if x & 1) if ok else -1)' "$1"; }
  lin=0; [ "$(uname)" = Linux ] && lin=1
  [ $lin = 1 ] && { sync; python3 -c 'import os, sys; fd = os.open(sys.argv[1], os.O_RDONLY); os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)' "$t/b.img"; }
  out=$(drive 90 "busybox shell" 'md5sum /dev/vda /dev/vdb; dd if=/dev/urandom of=/dev/vda bs=65536 count=16 oflag=direct 2>/dev/null; sync; echo NC-$(dd if=/dev/vda bs=65536 count=16 2>/dev/null | md5sum | cut -c1-12)-DONE\n' "-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/a.img:nocache,$t/b.img:ro:nocache" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  host=$(head -c 1048576 "$t/a.img" | python3 -c 'import hashlib,sys; print(hashlib.md5(sys.stdin.buffer.read()).hexdigest()[:12])')
  [ "$(grep -c "^$want  /dev/vd" <<<"$out")" = 2 ] && grep -aq "^NC-$host-DONE" <<<"$out" && grn "ok: :nocache disks read and write as any (one also :ro)" || { red "failed: :nocache disks"; grep -a "vd\|NC-" <<<"$out" | tail -3; fail=1; }
  if [ $lin = 1 ]; then
    if grep -aq 'no O_DIRECT here' <<<"$out"; then echo "skipped: this file system has no O_DIRECT ($(df --output=fstype "$t" | tail -1))"
    elif [ "$(stat -f -c %T "$t")" = tmpfs ]; then echo "skipped: on tmpfs a file's page cache is the file (the emulated CI host's /tmp)"
    else
      cached=$(resident "$t/b.img" 2>/dev/null)
      [ "${cached:-999999999}" -le 65536 ] && grn "ok: :nocache on Linux: the 8 MiB the guest read left $cached bytes in the host page cache" || { red "failed: :nocache on Linux left $cached bytes of b.img in the page cache"; fail=1; }
    fi
  fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ]; then
  echo "== 8c. discard (TRIM): what the guest frees, the host frees"
  # 16 MiB written into a sparse 64 MiB image, then blkdiscard of it: the
  # image's blocks go back to the host, the range reads as zeros, and the
  # data before it is untouched (src/virtio/blk.bend, DISCARD)
  t=$(mktemp -d)
  dd if=/dev/zero of="$t/d.img" bs=1048576 count=0 seek=64 2>/dev/null
  head -c 1048576 /dev/urandom | dd of="$t/d.img" conv=notrunc 2>/dev/null
  want=$(head -c 1048576 "$t/d.img" | python3 -c 'import hashlib,sys; print(hashlib.md5(sys.stdin.buffer.read()).hexdigest())')
  ( (slp 8; printf 'dd if=/dev/urandom of=/dev/vda bs=1048576 seek=1 count=16 oflag=direct 2>/dev/null; sync; echo WROTE-$((1+1))\n'; slp 6; printf 'blkdiscard -o 1048576 -l 16777216 /dev/vda; echo DIS-rc=$?; echo NONZERO-$(dd if=/dev/vda bs=1048576 skip=1 count=16 2>/dev/null | tr -d "\\000" | wc -c); echo TRIM-DONE\n'; slp 6; printf 'poweroff -f\n'; slp 2) \
    | alarm 90 ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/d.img" --cmdline "$GCON quiet" > "$t/out" 2>&1 & )
  full=0
  for _ in $(seq $((40 * SLOW))); do grep -aq 'WROTE-2' "$t/out" 2>/dev/null && { sleep 1; full=$(du -k "$t/d.img" | cut -f1); break; }; sleep 0.5; done
  for _ in $(seq $((60 * SLOW))); do grep -aq 'stopped' "$t/out" 2>/dev/null && break; sleep 0.5; done
  after=$(du -k "$t/d.img" | cut -f1)
  got=$(head -c 1048576 "$t/d.img" | python3 -c 'import hashlib,sys; print(hashlib.md5(sys.stdin.buffer.read()).hexdigest())')
  if grep -aq 'DIS-rc=0' "$t/out" && grep -aq '^NONZERO-0' <<<"$(tr -d '\r' < "$t/out")" && [ "$full" -gt $((after + 15000)) ] && [ "$got" = "$want" ]; then
    grn "ok: discard frees the host's blocks ($full -> $after KiB), reads zeros, keeps the rest"
  else red "failed: discard ($full -> $after KiB)"; grep -a "DIS-rc\|NONZERO\|blkdiscard" "$t/out" | tail -3; fail=1; fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ] && command -v qemu-img >/dev/null; then
  echo "== 8d. discard on a qcow2 image: its clusters freed, then reused; qemu-img check clean"
  # 16 MiB written, discarded (the image's clusters let go, holes on the
  # host), then 16 MiB more written: the freed clusters are taken again
  # (Store.alloc), so the image does not grow, and reads back what was written
  t=$(mktemp -d)
  qemu-img create -q -f qcow2 "$t/d.qcow2" 64M
  ( (slp 8; printf 'dd if=/dev/urandom of=/dev/vda bs=1048576 seek=1 count=16 oflag=direct 2>/dev/null; sync; echo WROTE-$((1+1))\n'; slp 6; printf 'blkdiscard -o 1048576 -l 16777216 /dev/vda; echo DIS-rc=$?; echo NONZERO-$(dd if=/dev/vda bs=1048576 skip=1 count=16 2>/dev/null | tr -d "\\000" | wc -c); echo TRIM-DONE\n'; slp 6; printf 'dd if=/dev/urandom of=/tmp/x bs=1048576 count=16 2>/dev/null; echo WANT-$(md5sum < /tmp/x | cut -c1-12); dd if=/tmp/x of=/dev/vda bs=1048576 seek=1 oflag=direct 2>/dev/null; sync; echo GOT-$(dd if=/dev/vda bs=1048576 skip=1 count=16 2>/dev/null | md5sum | cut -c1-12)\n'; slp 8; printf 'poweroff -f\n'; slp 2) \
    | alarm 120 ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/d.qcow2" --cmdline "$GCON quiet" > "$t/out" 2>&1 & )
  full=0; size1=0
  for _ in $(seq $((40 * SLOW))); do grep -aq 'WROTE-2' "$t/out" 2>/dev/null && { sleep 1; full=$(du -k "$t/d.qcow2" | cut -f1); size1=$(wc -c < "$t/d.qcow2" | tr -d ' '); break; }; sleep 0.5; done
  for _ in $(seq $((40 * SLOW))); do grep -aq 'TRIM-DONE' "$t/out" 2>/dev/null && { sleep 1; break; }; sleep 0.5; done
  after=$(du -k "$t/d.qcow2" | cut -f1)
  for _ in $(seq $((80 * SLOW))); do grep -aq 'stopped' "$t/out" 2>/dev/null && break; sleep 0.5; done
  size2=$(wc -c < "$t/d.qcow2" | tr -d ' ')
  o=$(tr -d '\r' < "$t/out")
  want=$(grep -ao '^WANT-[0-9a-f]*' <<<"$o" | cut -c6-); got=$(grep -ao '^GOT-[0-9a-f]*' <<<"$o" | cut -c5-)
  if grep -aq 'DIS-rc=0' <<<"$o" && grep -aq '^NONZERO-0' <<<"$o" && [ "$full" -gt $((after + 15000)) ] && [ -n "$want" ] && [ "$want" = "$got" ] && [ "$size2" -le $((size1 + 262144)) ] && qemu-img check -q "$t/d.qcow2"; then
    grn "ok: discard on qcow2 frees its clusters ($full -> $after KiB) and the next writes reuse them (size $size1 -> $size2); qemu-img check clean"
  else red "failed: qcow2 discard and reuse ($full -> $after KiB, size $size1 -> $size2, data $want/$got)"; grep -a "DIS-rc\|NONZERO" "$t/out" | tail -3; qemu-img check "$t/d.qcow2" | tail -3; fail=1; fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ] && command -v qemu-img >/dev/null; then
  echo "== 8f. discard of compressed qcow2 clusters; an image with internal snapshots is kept read-only"
  # a compressed image (compressed clusters share host clusters): the guest
  # discards its first 16 MiB, which then read zeros; the image shrinks and
  # qemu-img check is clean (no leak, no count off; Store.dis.entry). An
  # image with an internal snapshot shares its L2 tables with it, so it is
  # attached read-only: the discard is refused and the file is unchanged
  t=$(mktemp -d)
  python3 -c 'import sys; sys.stdout.buffer.write(b"".join(b"%031d\n" % i for i in range(1048576)))' > "$t/base.raw"
  qemu-img convert -q -c -O qcow2 "$t/base.raw" "$t/comp.qcow2"
  qemu-img convert -q -O qcow2 "$t/base.raw" "$t/snap.qcow2"
  qemu-img snapshot -c s1 "$t/snap.qcow2"
  cp "$t/snap.qcow2" "$t/snap0.qcow2"
  csize1=$(du -k "$t/comp.qcow2" | cut -f1)
  ( (slp 8; printf 'for d in vda vdb; do blkdiscard -o 0 -l 16777216 /dev/$d 2>/dev/null; echo DIS-$d-rc=$?; echo NONZERO-$d-$(dd if=/dev/$d bs=1048576 count=16 iflag=direct 2>/dev/null | tr -d "\\000" | wc -c); done; echo TRIM-DONE\n'; slp 8; printf 'poweroff -f\n'; slp 2) \
    | alarm 90 ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/comp.qcow2,$t/snap.qcow2" --cmdline "$GCON quiet" > "$t/out" 2>&1 & )
  for _ in $(seq $((80 * SLOW))); do grep -aq 'stopped' "$t/out" 2>/dev/null && break; sleep 0.5; done
  o=$(tr -d '\r' < "$t/out")
  csize2=$(du -k "$t/comp.qcow2" | cut -f1)
  qemu-img check -q "$t/comp.qcow2" && cok=1 || cok=0
  cmp -s "$t/snap.qcow2" "$t/snap0.qcow2" && same=1 || same=0
  if grep -aq 'DIS-vda-rc=0' <<<"$o" && grep -aq '^NONZERO-vda-0' <<<"$o" && grep -aq 'DIS-vdb-rc=1' <<<"$o" && grep -aq 'has internal snapshots' <<<"$o" \
      && [ $cok = 1 ] && [ $same = 1 ] && [ "$csize2" -lt "$csize1" ]; then
    grn "ok: discard of compressed clusters ($csize1 -> $csize2 KiB, reads zeros, qemu-img check clean); an image with internal snapshots stays read-only and unchanged"
  else red "failed: compressed/snapshot qcow2 discard (compressed $csize1 -> $csize2 KiB, check $cok, snapshot image unchanged $same)"; grep -a "DIS-\\|NONZERO\\|internal" "$t/out" | tail -5; qemu-img check "$t/comp.qcow2" | tail -3; fail=1; fi
  rm -rf "$t"
fi

# (the guest's bench program is arm64's)
if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ] && arm; then
  echo "== 8g. write zeroes: with UNMAP the host frees the blocks; without, they stay allocated"
  # the guest's fallocate on /dev/vda (tests/guest/bench.c punch, zero):
  # virtio-blk WRITE_ZEROES (src/virtio/blk.bend). Both ranges read zeros
  t=$(mktemp -d)
  head -c 33554432 /dev/urandom > "$t/d.img"
  full=$(du -k "$t/d.img" | cut -f1)
  out=$(drive 60 "busybox shell" '/bin/bench punch /dev/vda 4096 16777216; echo; echo NZ1-$(dd if=/dev/vda bs=4096 skip=1 count=4096 2>/dev/null | tr -d "\\000" | wc -c); /bin/bench zero /dev/vda 20971520 4194304; echo; echo NZ2-$(dd if=/dev/vda bs=1048576 skip=20 count=4 2>/dev/null | tr -d "\\000" | wc -c)-DONE\n' "-DONE" 'poweroff -f\n' -- \
    ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/d.img" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
  after=$(du -k "$t/d.img" | cut -f1)
  if [ "$(grep -ac '^FALLOC-0' <<<"$out")" = 2 ] && grep -aq '^NZ1-0' <<<"$out" && grep -aq '^NZ2-0-DONE' <<<"$out" && [ "$after" -le $((full - 15000)) ]; then
    grn "ok: write zeroes: 16 MiB with UNMAP freed ($full -> $after KiB), 4 MiB without stays allocated; both read zeros"
  else red "failed: write zeroes ($full -> $after KiB)"; grep -a "FALLOC\|NZ" <<<"$out" | tail -4; fail=1; fi
  rm -rf "$t"
fi

e2=""
for d in "" /opt/homebrew/opt/e2fsprogs/sbin/ /usr/local/opt/e2fsprogs/sbin/ /sbin/ /usr/sbin/; do [ -x "${d}mke2fs" ] && [ -x "${d}debugfs" ] && [ -x "${d}e2fsck" ] && { e2=${d:-$(dirname "$(command -v mke2fs)")/}; break; }; done
if [ -f host/main.bend ] && [ -n "$e2" ]; then
  echo "== 8h. bend-vmm sparsify: a stopped VM's ext4 free space back to the host"
  # an ext4 image with a file deleted (debugfs), on the whole disk and in a
  # partition at 1 MiB (MBR): sparsify punches the free blocks; e2fsck stays
  # clean, the file kept reads back; a file system not cleanly unmounted is
  # skipped, an image in use refused
  t=$(mktemp -d); mkdir "$t/d"
  head -c 41943040 /dev/urandom > "$t/d/gone"; head -c 20971520 /dev/urandom > "$t/d/keep"
  want=$(python3 -c 'import hashlib,sys; print(hashlib.md5(open(sys.argv[1],"rb").read()).hexdigest())' "$t/d/keep")
  truncate -s 128m "$t/fs.img"; "${e2}mke2fs" -q -t ext4 -b 4096 -d "$t/d" "$t/fs.img"; "${e2}debugfs" -w -R "rm gone" "$t/fs.img" >/dev/null 2>&1
  python3 -c 'import struct,sys; fs=open(sys.argv[1],"rb").read(); m=bytearray(512); m[446:462]=struct.pack("<BBBBBBBBII",0,0,0,0,0x83,0,0,0,2048,len(fs)//512); m[510]=0x55; m[511]=0xAA; f=open(sys.argv[2],"wb"); f.write(m); f.seek(1048576); f.write(fs)' "$t/fs.img" "$t/part.img"
  cp "$t/fs.img" "$t/whole.img"; cp "$t/fs.img" "$t/dirty.img"; printf '\000' | dd of="$t/dirty.img" bs=1 seek=1082 conv=notrunc 2>/dev/null
  b1=$(du -k "$t/whole.img" | cut -f1); b2=$(du -k "$t/part.img" | cut -f1)
  o=$(./out/bend-vmm sparsify "$t/whole.img" "$t/part.img" "$t/dirty.img" 2>&1)
  a1=$(du -k "$t/whole.img" | cut -f1); a2=$(du -k "$t/part.img" | cut -f1)
  dd if="$t/part.img" of="$t/p.img" bs=1048576 skip=1 2>/dev/null
  ok=1
  for img in whole p; do "${e2}e2fsck" -fn "$t/$img.img" >/dev/null 2>&1 || ok=0
    "${e2}debugfs" -R "dump keep $t/$img.keep" "$t/$img.img" >/dev/null 2>&1
    [ "$(python3 -c 'import hashlib,sys; print(hashlib.md5(open(sys.argv[1],"rb").read()).hexdigest())' "$t/$img.keep" 2>/dev/null)" = "$want" ] || ok=0; done
  # (the lock held until the refusal is seen: a slow host's slp outlasts any
  # fixed time)
  python3 -c 'import fcntl,time,sys; f=open(sys.argv[1],"r+b"); fcntl.flock(f, fcntl.LOCK_EX); open(sys.argv[2],"w").close(); time.sleep(600)' "$t/whole.img" "$t/locked" & lk=$!
  for _ in $(seq $((20 * SLOW))); do [ -f "$t/locked" ] && break; sleep 0.5; done
  busy=$(./out/bend-vmm sparsify "$t/whole.img" 2>&1); kill $lk 2>/dev/null; wait $lk 2>/dev/null
  if [ $ok = 1 ] && [ "$a1" -le $((b1 - 30000)) ] && [ "$a2" -le $((b2 - 30000)) ] && grep -q "skipped" <<<"$o" && grep -q "cannot open" <<<"$busy"; then
    grn "ok: sparsify ($b1 -> $a1 KiB on the whole disk, $b2 -> $a2 KiB in a partition; e2fsck clean, the kept file intact; a dirty one skipped, one in use refused)"
  else red "failed: sparsify ($b1 -> $a1, $b2 -> $a2 KiB, checks $ok)"; echo "$o" | tail -6; echo "$busy"; fail=1; fi
  rm -rf "$t"
fi

if [ -f host/main.bend ] && [ "${SKIP_GUEST:-0}" != 1 ] && command -v hdiutil >/dev/null; then
  echo "== 9. a full host disk: the guest sees I/O errors, not lost writes"
  t=$(mktemp -d)
  if hdiutil create -quiet -size 3m -fs APFS -volname bendfull "$t/full.dmg" && hdiutil attach -quiet -mountpoint "$t/mnt" "$t/full.dmg"; then
    dd if=/dev/zero of="$t/mnt/d.img" bs=1048576 count=0 seek=64 2>/dev/null
    out=$(drive 90 "busybox shell" 'dd if=/dev/urandom of=/dev/vda bs=1M count=8 oflag=direct; echo FULL-DONE\n' "FULL-DONE" 'poweroff -f\n' -- \
      ./out/bend-vmm --mem 256 --kernel $GIMG --initrd $GI --disk "$t/mnt/d.img" --cmdline "$GCON quiet" 2>&1 | tr -d '\r')
    grep -aq "dd: error writing '/dev/vda': I/O error" <<<"$out" && grn "ok: writes past a full host disk fail in the guest (IOERR)" || { red "failed: full host disk"; grep -a "records\|error" <<<"$out" | tail -3; fail=1; }
    hdiutil detach -quiet "$t/mnt"
  else
    echo "skipped: cannot make a small volume"
  fi
  rm -rf "$t"
fi

if [ $fail = 0 ]; then grn "CHECK-MAC OK"; else red "CHECK-MAC FAILED"; fi
exit $fail

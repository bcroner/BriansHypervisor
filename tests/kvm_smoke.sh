#!/bin/sh
# End-to-end test on a Linux host with /dev/kvm: boots a real kernel in bhv and
# checks SMP, disk, network, console input, snapshots and (with gdb) the debugger.
#
#   tests/kvm_smoke.sh <bhv> <kernel: bzImage or Image> [static busybox]
#
# Plain POSIX sh, so it also runs in a busybox initramfs.
set -eu

BHV=$1
KERNEL=$2
BUSYBOX=${3:-$(command -v busybox)}
W=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null || true; rm -r "$W"' EXIT
FAILED=0

case $(uname -m) in
    x86_64) CON="console=ttyS0 reboot=k pci=off"; OFF="reboot -f" ;;
    aarch64) CON="console=ttyAMA0"; OFF="poweroff -f" ;;
    *) echo "unsupported host"; exit 1 ;;
esac

expect() {   # expect <description> <log> <pattern>
    if grep -aq "$3" "$2"; then echo "ok:   $1"; else echo "FAIL: $1"; FAILED=1; tail -n 40 "$2"; fi
}

wait_for() {   # wait_for <log> <pattern> <seconds>
    n=0
    while [ $n -lt "$3" ] && ! grep -aq "$2" "$1" 2>/dev/null; do sleep 1; n=$((n + 1)); done
}

# ---- guest root file system
mkdir -p "$W/r/bin" "$W/r/dev" "$W/r/proc" "$W/r/sys" "$W/r/tmp" "$W/r/etc"
cp "$BUSYBOX" "$W/r/bin/busybox"
cat > "$W/r/lease" <<'G'
#!/bin/busybox sh
[ "$1" = bound ] && busybox ifconfig $interface $ip netmask $subnet && busybox route add default gw $router && echo "T: lease $ip"
exit 0
G
cat > "$W/r/init" <<G
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc p /proc; mount -t sysfs s /sys; mount -t devtmpfs d /dev 2>/dev/null
echo "T: cpus \$(nproc)"
if grep -q mode=tick /proc/cmdline; then i=0; while :; do i=\$((i+1)); echo "T: tick \$i"; sleep 1; done; fi
dd if=/dev/urandom of=/tmp/r bs=64k count=16 2>/dev/null
dd if=/tmp/r of=/dev/vda bs=64k seek=1 conv=fsync 2>/dev/null
echo 3 > /proc/sys/vm/drop_caches
dd if=/dev/vda bs=64k skip=1 count=16 2>/dev/null | cmp - /tmp/r && echo "T: disk ok"
ifconfig lo up; ifconfig eth0 up; udhcpc -i eth0 -s /lease -q -n -f >/dev/null 2>/tmp/e; ifconfig eth0 | grep -q 10.0.2.15 && echo "T: dhcp ok"
ping -c 1 10.0.2.2 >/dev/null && echo "T: ping ok"
wget -q -O - http://10.0.2.2:18080/big | md5sum | sed 's/^/T: md5 /'
echo "T: ready"; read x; echo "T: read \$x"
$OFF
G
chmod +x "$W/r/init" "$W/r/lease"
(cd "$W/r" && find . | "$BUSYBOX" cpio -o -H newc 2>/dev/null) > "$W/initrd"

# ---- 1. built-in guest
"$BHV" --cpus 2 > "$W/self" 2>&1 || true
expect "self-test guest" "$W/self" "OK!"

# ---- 2. Linux with every device
mkdir "$W/www"
dd if=/dev/urandom of="$W/www/big" bs=1024 count=4096 2>/dev/null
SUM=$(md5sum < "$W/www/big" | cut -d' ' -f1)
"$BUSYBOX" httpd -f -p 127.0.0.1:18080 -h "$W/www" &
dd if=/dev/zero of="$W/disk" bs=1024 count=4096 2>/dev/null
( wait_for "$W/linux" "T: ready" 180; echo hello-guest; sleep 5 ) |
    timeout 240 "$BHV" --cpus 2 --ram 512 --kernel "$KERNEL" --initrd "$W/initrd" --disk "$W/disk" \
        --net-host-loopback --cmdline "$CON" > "$W/linux" 2>&1 || true
expect "Linux SMP boot" "$W/linux" "T: cpus 2"
expect "virtio-blk" "$W/linux" "T: disk ok"
expect "DHCP" "$W/linux" "T: dhcp ok"
expect "ping gateway" "$W/linux" "T: ping ok"
expect "4 MB TCP download" "$W/linux" "T: md5 $SUM"
expect "console input" "$W/linux" "T: read hello-guest"
expect "clean shutdown" "$W/linux" "VM stopped: guest"

# ---- 3. snapshot and resume
"$BHV" --cpus 2 --ram 256 --kernel "$KERNEL" --initrd "$W/initrd" --net --cmdline "$CON mode=tick quiet" \
    --save-state "$W/snap" < /dev/null > "$W/s1" 2>&1 &
VM=$!
wait_for "$W/s1" "T: tick 3" 120
kill -USR1 $VM
wait_for "$W/s1" "Saved VM snapshot" 60
sleep 3   # it must keep running after the snapshot
kill -TERM $VM
wait $VM || true
expect "snapshot of a running VM" "$W/s1" "Saved VM snapshot"
LAST=$(sed '/Saved VM snapshot/q' "$W/s1" | grep -a "T: tick" | tail -n 1 | tr -dc 0-9)
expect "original keeps running" "$W/s1" "T: tick $((LAST + 2))"
timeout 10 "$BHV" --cpus 2 --ram 256 --net --load-state "$W/snap" < /dev/null > "$W/s2" 2>&1 || true
expect "copy resumes at tick $((LAST + 1))" "$W/s2" "T: tick $((LAST + 1))"
expect "copy keeps running" "$W/s2" "T: tick $((LAST + 3))"

# ---- 4. debugger
if command -v "${GDB:-gdb}" >/dev/null; then
    timeout 120 "$BHV" --cpus 2 --ram 256 --kernel "$KERNEL" --initrd "$W/initrd" \
        --cmdline "$CON mode=tick quiet" --gdb 12345 < /dev/null > "$W/g1" 2>&1 &
    sleep 1
    cat > "$W/gdb" <<'G'
set pagination off
set confirm off
target remote :12345
set $start = $pc
stepi
printf "R: stepped %d\n", $pc != $start
continue
printf "R: interrupted\n"
set $here = $pc
break *$pc
continue
printf "R: breakpoint %d\n", $pc == $here
delete
detach
G
    ( wait_for "$W/g1" "T: tick 2" 60; kill -INT "$(cat "$W/gdbpid")" ) &
    sh -c 'echo $$ > "$1/gdbpid"; exec timeout 90 "$2" -nx -batch -x "$1/gdb"' sh "$W" "${GDB:-gdb}" > "$W/g2" 2>&1 || true
    expect "gdb single step" "$W/g2" "R: stepped 1"
    expect "gdb interrupt" "$W/g2" "R: interrupted"
    expect "gdb breakpoint" "$W/g2" "R: breakpoint 1"
    sleep 3
    expect "guest runs on after detach" "$W/g1" "T: tick"
fi

[ $FAILED = 0 ] && echo "All KVM tests passed"
exit $FAILED

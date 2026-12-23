#!/bin/bash
# What the scheduler does on a running system, for the faults no look at the
# built code shows. By hand, as root, on a test machine with nothing else to
# do and no other sched_ext scheduler loaded; about 30 s:
#   tests/live.sh build/scx_tachi
# A virtual machine has no slow cores: the last third of its CPUs passes for a
# cluster of them, in a made-up sysfs.
set -u
loader=$1
fail=0
t=$(mktemp -d)
front=/sys/fs/cgroup/audit.slice/app.slice/front
trap 'stop; rmdir $front ${front%/*} ${front%/*/*} 2>/dev/null; rm -rf "$t"' EXIT

ok() { if [ "${2:-none}" "$3" "$4" ] 2>/dev/null; then echo "ok: $1 ($2)"; else echo "FAIL: $1 ($2)"; fail=1; fi; }
start() {
  "$loader" "$@" > "$t/log" 2>&1 & pid=$!
  for ((i = 0; i < 50; i++)); do grep -q tachi /sys/kernel/sched_ext/root/ops 2>/dev/null && return; sleep .1; done
  echo "FAIL: the scheduler did not start"; cat "$t/log"; exit 1
}
stop() { [ -n "${pid:-}" ] && kill "$pid" 2>/dev/null && wait "$pid" 2>/dev/null; pid=; }
counted() { grep -o "$1=[0-9]*" "$t/log" | tail -1 | cut -d= -f2; } # totals since the start

[ "$(cat /sys/kernel/sched_ext/state)" = disabled ] || { echo "another sched_ext scheduler is running"; exit 2; }
${CC:-cc} -std=gnu17 -O2 -Wall -Wextra -Werror -pthread "${0%/*}/live-test.c" -o "$t/live" || exit 1
n=$(nproc)
slow=$((n - n / 3))
. "${0%/*}/cluster.sh"
mkdir -p "$t/sys"; echo 0-$((n - 1)) | tee "$t/sys/possible" > "$t/sys/online"
cluster 0 $((slow - 1)) 1024; cluster $slow $((n - 1)) 486

start --sysfs "$t/sys" --stats 1
ok "busy work leaves a slow core for an idle fast one, ms" "$("$t/live" climb "$slow" "$slow")" -lt 100
ok "it gets a fast core that pauses for less than a tick, % of its time" "$("$t/live" pauses "$slow" 3)" -gt 60
sleep 1.2
ok "the fast core calls for it, times" "$(counted called)" -gt 5
for ms in 2 5 20; do
  # The host of a virtual machine stops a CPU now and then, for as long: again, then.
  for try in 1 2 3; do still=$("$t/live" interrupted $ms 15); [ "${still:-9999}" -lt $((ms * 1000 / 2 + 500)) ] && break; done
  ok "a program is moved when real-time work takes its core for $ms ms, us" "$still" -lt $((ms * 1000 / 2 + 500))
done
stop

start --stats 1
ok "three busy threads a core share alike, slowest in %" "$("$t/live" share $((n * 3)) 4)" -gt 80
stop

start --stats 1
ok "a program that wakes interrupts one that was alone for long, us" "$("$t/live" alone "$n" 25)" -lt 300
m=$("$t/live" turns 1)
sleep 1.2
ok "programs that take turns share a core, of $m turns" "$(counted given)" -gt $((m * 8 / 10))
stop

touch "$t/game"; mkdir -p "$front"
echo +cpu > /sys/fs/cgroup/audit.slice/cgroup.subtree_control; echo +cpu > /sys/fs/cgroup/audit.slice/app.slice/cgroup.subtree_control
echo 200 > "$front/cpu.weight"
start --sysfs "$t/sys" --stats 1
ok "the app in front leaves the slow cores though its threads take turns, %" "$(bash -c "echo \$\$ > $front/cgroup.procs; exec '$t/live' turns 2 $slow")" -gt 80
stop

start --stats 1
for try in 1 2 3; do
  "$t/live" share "$n" 4 > /dev/null & # other work, on every CPU
  late=$(bash -c "echo \$\$ > $front/cgroup.procs; exec '$t/live' beside 3"); wait $!
  [ "${late:-999}" -lt 12 ] && break
done
ok "the app in front keeps clear of a core that real-time work holds, waits over 1 ms of 1000" "$late" -lt 12
stop

start --stats 1 --game-file "$t/game"
frames=$(bash -c "echo \$\$ > $front/cgroup.procs; exec '$t/live' game 4")
sleep 1.2
ok "frames seen without the Vulkan loader, of $frames" "$(counted handed)" -gt $((frames * 95 / 100))
ok "and none seen twice" "$(counted handed)" -le "$frames"
stop

start --stats 1
woken=$(bash -c "echo \$\$ > $front/cgroup.procs; exec '$t/live' steady $n 3")
sleep 1.2
ok "helpers of an early frame interrupt nobody, of $woken" "$(counted early)" -gt $((woken / 2))
stop

[ $fail = 0 ] && echo "live checks passed"
exit $fail

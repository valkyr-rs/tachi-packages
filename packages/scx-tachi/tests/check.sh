#!/bin/bash
# The loader's own checks, run by the package's check(): option values,
# the topology read from a made-up sysfs (an M4 Pro: one efficiency
# cluster, two performance clusters) and how it ranks the cores, and what
# the built scheduling code holds. Nothing here needs root or a scheduler.
set -u
loader=$1 obj=$2
fail=0
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT

bad() { echo "FAIL: $*"; fail=1; }

. "${0%/*}/cluster.sh"

# How long a task can wait, against the kernel's watchdog.
${CC:-cc} -std=gnu17 -O2 -Wall -Wextra -Werror -Isched tests/bounds-test.c -o "$t/bounds-test" && "$t/bounds-test" ||
  bad "waits"
grep -q 'timeout_ms.*= 10000,' sched/scx_tachi.bpf.c || bad "bounds-test.c is about another watchdog limit"

# How fast a core is asked to run.
${CC:-cc} -std=gnu17 -O2 -Wall -Wextra -Werror -Isched tests/speed-test.c -o "$t/speed-test" && "$t/speed-test" ||
  bad "speeds"

mkdir -p "$t/sys"
echo 0-13 > "$t/sys/possible"; echo 0-13 > "$t/sys/online"
cluster 0 3 486; cluster 4 8 1024; cluster 9 13 1024

out=$("$loader" --sysfs "$t/sys" --print-topology) || bad "topology not read"
grep -q '^cpus 14 online 14 llcs 3 nodes 1 cores 14 smt 0 tiers 2 by capacity$' <<<"$out" || bad "summary: $(head -1 <<<"$out")"
for c in 0 3; do grep -q "^cpu $c llc 0 .* tier 1 " <<<"$out" || bad "efficiency cpu $c not ranked last"; done
for c in 4 13; do grep -q "^cpu $c llc [12] .* tier 0 " <<<"$out" || bad "performance cpu $c not ranked first"; done

grep -q '^cpu 0 .* capacity 486$' <<<"$out" && grep -q '^cpu 13 .* capacity 1024$' <<<"$out" || bad "capacities"

# Power: a battery and a charger, plugged in or not; a desktop with neither.
mkdir -p "$t/ps/BAT0" "$t/ps/AC"
echo Battery > "$t/ps/BAT0/type"; echo 1 > "$t/ps/BAT0/present"
echo Mains > "$t/ps/AC/type"; echo 1 > "$t/ps/AC/online"
pw() { "$loader" --sysfs "$t/sys" --print-topology --power-supply "$t/ps" --game-file "$t/game" | grep '^battery'; }
[ "$(pw)" = "battery 0 game 0" ] || bad "plugged in: $(pw)"
echo 0 > "$t/ps/AC/online"
[ "$(pw)" = "battery 1 game 0" ] || bad "unplugged: $(pw)"
touch "$t/game"
[ "$(pw)" = "battery 1 game 1" ] || bad "game: $(pw)"
rm -rf "$t/ps/BAT0" "$t/game"
[ "$(pw)" = "battery 0 game 0" ] || bad "no battery: $(pw)"

# Temperatures: the die's zone, or each part's where there is none (M2 Pro).
zone() { # number type limit
  mkdir -p "$t/heat/thermal_zone$1"; echo "$2" > "$t/heat/thermal_zone$1/type"
  echo passive > "$t/heat/thermal_zone$1/trip_point_0_type"; echo "$3" > "$t/heat/thermal_zone$1/trip_point_0_temp"
}
heat() { "$loader" --sysfs "$t/sys" --print-topology --thermal "$t/heat" | grep '^heat'; }
[ "$(heat)" = "heat 0" ] || bad "no sensors: $(heat)"
zone 0 cpu-e0-thermal 105000; zone 1 battery-thermal 60000
for c in 0 1 2 3 4 5 6 7; do zone $((c + 2)) cpu-p0$c-thermal 105000; zone $((c + 10)) cpu-p1$c-thermal 105000; done
[ "$(heat)" = "heat 17" ] || bad "M2 Pro sensors: $(heat)"
zone 18 cpu-die-thermal 116000; zone 19 gpu0-thermal 110000
[ "$(heat)" = "heat 2" ] || bad "M4 Pro sensors: $(heat)"

out=$("$loader" --sysfs "$t/sys" --print-topology --powersave)
grep -q '^cpu 0 .* tier 0 ' <<<"$out" && grep -q '^cpu 13 .* tier 1 ' <<<"$out" || bad "power saving does not put the efficiency cores first"

for c in 0 1 2 3; do echo 1024 > "$t/sys/cpu$c/cpu_capacity"; done
out=$("$loader" --sysfs "$t/sys" --print-topology)
grep -q 'tiers 1 by none$' <<<"$out" || bad "matching cores ranked: $(head -1 <<<"$out")"
out=$("$loader" --sysfs "$t/sys" --print-topology --test-tiers 2)
grep -q '^cpu 0 .* tier 0 ' <<<"$out" && grep -q '^cpu 13 .* tier 1 ' <<<"$out" || bad "test split"

echo 0-5000 > "$t/sys/possible"
"$loader" --sysfs "$t/sys" --print-topology >/dev/null 2>&1 && bad "a machine past the CPU limit was accepted"
echo 0-13 > "$t/sys/possible"; echo "0-3,x" > "$t/sys/online"
"$loader" --sysfs "$t/sys" --print-topology >/dev/null 2>&1 && bad "a broken CPU list was accepted"

for a in "--slice-us 0" "--slice-us 12x" "--slice-us -5" "--stats 0" "--stats nan" \
         "--lag-bound-us 99999999999999999999" "--test-tiers 9" "--exit-dump-len 1e9" "stray"; do
  "$loader" $a --print-topology >/dev/null 2>&1; [ $? = 2 ] || bad "accepted: $a"
done
"$loader" --help 2>&1 | grep -q -- '--no-focus' || bad "help"

btf=$(bpftool btf dump file "$obj") || bad "no BTF in $obj"
for f in pick_focus pick_idle_focus focus_tick_target bpfland_select_cpu bpfland_enqueue bpfland_tick speed_rest \
         outranked shorter_queue frame_handed; do
  grep -q "FUNC '$f'" <<<"$btf" || bad "the scheduling code lacks $f"
done
for v in tiers_reversed cpu_capacity nr_llcs on_battery gaming ended; do
  grep -q "VAR '$v'" <<<"$btf" || bad "the scheduling code lacks $v"
done
# What every switch in a game writes shares no cache line (128 bytes on these
# processors) with what every CPU reads.
line=$(grep "game_line'" <<<"$btf" >/dev/null && grep -oE "offset=[0-9]+ size=[0-9]+ \(VAR 'game_line'\)" <<<"$btf" | tr -dc '0-9 ')
read -r at size _ <<<"$line"
[ -n "${size:-}" ] && [ $((at % 128)) = 0 ] && [ "$size" = 128 ] || bad "the game counters are not on a cache line of their own: ${line:-not found}"
for n in kwin_wayland Xwayland gamescope pipewire pipewire-pulse wireplumber; do
  strings "$obj" | grep -qx "$n" || bad "the screen and sound list lacks $n"
done
# The one place every driver's finished frames pass, Apple's too.
for p in tachi_flip tachi_display; do
  grep -A3 "^SEC(\"kprobe/drm_send_event_timestamp_locked\")" sched/*.bpf.h | grep -q "int $p(" || bad "$p does not see every frame"
done
# Without it, wakeups by timers pass for wakeups by whatever runs at the time.
strings "$obj" | grep -qx local_interrupt_disable_state || bad "interrupts are not told apart on Tachi's kernel"
strings "$obj" | grep -qx tachi || bad "the scheduler is not named tachi"

[ $fail = 0 ] && echo "scx_tachi checks passed"
exit $fail

# For check.sh and live.sh: a made-up sysfs in $t/sys.
# A cluster: CPUs $1-$2, capacity $3, sharing their L2.
cluster() {
  for ((c = $1; c <= $2; c++)); do
    d=$t/sys/cpu$c
    mkdir -p "$d/cache/index0" "$d/cache/index2" "$d/topology" "$d/node0"
    echo 1 > "$d/cache/index0/level"; echo "$c" > "$d/cache/index0/shared_cpu_list"
    echo 2 > "$d/cache/index2/level"; echo "$1-$2" > "$d/cache/index2/shared_cpu_list"
    echo "$c" > "$d/topology/thread_siblings_list"
    echo "$3" > "$d/cpu_capacity"
  done
}

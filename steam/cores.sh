# /usr/lib/steam-arm/cores.sh: the SM8250 big-core reading, sourced by steam-env and
# steam-arm-game-launch. POSIX sh; every function runs in a subshell, so sourcing leaks
# no variables.

# The big cores are every CPU outside the little cluster. The little cluster is the
# lowest-numbered cpufreq policy (policy0, cpus 0-3 on SM8250); without cpufreq data,
# fall back to the known SM8250 split 4-7.
pocknix_big_cores() (
  first=""
  for d in /sys/devices/system/cpu/cpufreq/policy[0-9]*; do
    [ -r "${d}/related_cpus" ] || continue
    n="${d##*policy}"
    if [ -z "${first}" ] || [ "${n}" -lt "${first}" ]; then first="${n}"; fi
  done
  if [ -z "${first}" ]; then
    printf '4,5,6,7'
    return
  fi
  little=" $(cat "/sys/devices/system/cpu/cpufreq/policy${first}/related_cpus") "
  list="$(for c in /sys/devices/system/cpu/cpu[0-9]*; do
    n="${c##*cpu}"
    case "${little}" in *" ${n} "*) continue ;; esac
    echo "${n}"
  done | sort -n | awk 'NR > 1 { s = "," } { l = l s $1 } END { print l }')"
  printf '%s' "${list:-4,5,6,7}"
)

# The big core whose cpu_capacity tops every other big core; empty when none stands out.
pocknix_prime_core() (
  for c in $(pocknix_big_cores | tr , ' '); do
    echo "${c} $(cat "/sys/devices/system/cpu/cpu${c}/cpu_capacity" 2>/dev/null)"
  done | sort -k2nr | awk 'NR == 1 { top = $1; cap = $2 } NR == 2 && $2 == cap { top = "" }
    END { if (cap != "") print top }'
)

# Comma list -> affinity mask ("3,4,5,6,7" -> "0xf8").
pocknix_cores_mask() (
  printf '%s\n' "$1" | awk -F, 'NF { m = 0; for (i = 1; i <= NF; i++) m += 2 ^ $i; printf "0x%x", m }'
)

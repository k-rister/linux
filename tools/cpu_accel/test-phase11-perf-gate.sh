#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only

set -eu

script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
tool=${CPU_ACCEL_TESTCTL:-$script_dir/cpu-accel-testctl}
target_cpus=${CPU_ACCEL_PHASE11_CPUS:-4,5,6,7}
duration_ms=${CPU_ACCEL_PHASE11_DURATION_MS:-1000}
period_us=${CPU_ACCEL_PHASE11_PERIOD_US:-1000}
threshold_ns=${CPU_ACCEL_PHASE11_P99_THRESHOLD_NS:-64}
join_delay_ms=$((duration_ms + 100))
output=$(mktemp /tmp/cpu-accel-phase11-perf-gate.XXXXXX)

fail()
{
	echo "cpu_accel phase11 perf gate: $*" >&2
	[ ! -f "$output" ] || cat "$output" >&2
	rm -f "$output"
	exit 1
}

cleanup()
{
	status=$?
	trap - EXIT
	rm -f "$output"
	exit "$status"
}

trap cleanup EXIT
trap 'exit 1' HUP INT TERM

[ "$(id -u)" -eq 0 ] || fail "run as root"
[ -x "$tool" ] || fail "control tool is not executable: $tool"
[ -c /dev/cpu_accel ] || fail "/dev/cpu_accel is unavailable"
for command in cat grep sed wc; do
	command -v "$command" >/dev/null 2>&1 || \
		fail "required command is unavailable: $command"
done
case "$duration_ms:$period_us:$threshold_ns" in
*[!0-9:]*|0:*|*:0:*|*:0) fail "duration, period, and threshold must be positive integers" ;;
esac

cpu_count=0
seen=
for cpu in $(printf '%s\n' "$target_cpus" | tr ',' ' '); do
	case "$cpu" in
	''|*[!0-9]*) fail "invalid CPU list: $target_cpus" ;;
	esac
	case ",$seen," in
	*",$cpu,"*) fail "CPU list contains duplicate CPU $cpu" ;;
	esac
	[ "$cpu" -ne 0 ] || fail "CPU 0 must remain in Linux"
	[ "$(cat "/sys/devices/system/cpu/cpu$cpu/online")" = 1 ] || \
		fail "target CPU $cpu is offline"
	seen="$seen,$cpu"
	cpu_count=$((cpu_count + 1))
done
[ "$cpu_count" -eq 4 ] || fail "CPU list must contain exactly four CPUs"

module_parameters=/sys/module/cpu_accel/parameters
[ -r "$module_parameters/mock_provider_signal_active_event" ] || \
	fail "mock-provider event trigger is unavailable"
[ -r "$module_parameters/mock_provider_event_count" ] || \
	fail "mock-provider event counter is unavailable"
[ -r "$module_parameters/mock_provider_route_irq_cpu" ] || \
	fail "mock-provider IRQ-routing admission state is unavailable"
[ "$(cat "$module_parameters/mock_provider_signal_active_event")" = 0 ] || \
	fail "active-event trigger is not clean"
[ "$(cat "$module_parameters/mock_provider_route_irq_cpu")" = -1 ] || \
	fail "mock-provider IRQ routing is not clean"
event_count_before=$(cat "$module_parameters/mock_provider_event_count")

"$tool" run --cpus "$target_cpus" --duration-ms "$duration_ms" \
	--period-us "$period_us" --workload user-oslat \
	--mock-device-perf --smp-join-delay-ms "$join_delay_ms" \
	>"$output" 2>&1 || fail "four-CPU mock-device user-oslat run failed"

grep -q '^state=0 mode=0 ' "$output" || \
	fail "four-CPU run did not reset to Linux mode"
prepared_line=$(grep '^prepared_mock_device state=2 dma_count=1 mmio_count=4$' \
	"$output" || true)
[ -n "$prepared_line" ] || \
	fail "prepared mock device did not have four mappings"
final_line=$(grep '^perf_final_device state=1 dma_count=0 mmio_count=0$' \
	"$output" || true)
[ -n "$final_line" ] || fail "mock device mappings did not clean up"
echo "$prepared_line"
echo "$final_line"

worker_lines=$(grep -c '^worker=[0-9][0-9]* cpu=[0-9][0-9]* state=' \
	"$output" || true)
successful_lines=$(grep -c \
	'^worker=[0-9][0-9]* cpu=[0-9][0-9]* state=3 result=0 ' \
	"$output" || true)
[ "$worker_lines" -eq 4 ] || fail "expected four worker records, found $worker_lines"
[ "$successful_lines" -eq 4 ] || \
	fail "expected four successful workers, found $successful_lines"

worker_index=0
for cpu in $(printf '%s\n' "$target_cpus" | tr ',' ' '); do
	worker_line=$(grep "^worker=$worker_index cpu=$cpu state=3 result=0 " \
		"$output") || fail "missing successful worker $worker_index on CPU $cpu"
	for field in samples hist_total; do
		value=$(printf '%s\n' "$worker_line" |
			sed -n "s/.*[[:space:]]$field=\([0-9][0-9]*\).*/\1/p")
		[ -n "$value" ] && [ "$value" -gt 0 ] || \
			fail "worker $worker_index did not report $field"
	done
	for field in irq_count context_switches \
		   migration_detected user_escape_count; do
		value=$(printf '%s\n' "$worker_line" |
			sed -n "s/.*[[:space:]]$field=\([0-9][0-9]*\).*/\1/p")
		[ "$value" = 0 ] || \
			fail "worker $worker_index reported nonzero $field ($value)"
	done
	value=$(printf '%s\n' "$worker_line" |
		sed -n 's/.*[[:space:]]arch_counters_valid=\([0-9][0-9]*\).*/\1/p')
	[ "$value" = 1 ] || \
		fail "worker $worker_index architecture counters are invalid"
	p99=$(printf '%s\n' "$worker_line" |
		sed -n 's/.*[[:space:]]hist_p99_ns=\([0-9][0-9]*\).*/\1/p')
	[ -n "$p99" ] || fail "worker $worker_index did not report hist_p99_ns"
	[ "$p99" -le "$threshold_ns" ] || \
		fail "worker $worker_index p99 $p99 ns exceeds threshold $threshold_ns ns"
	max_lateness=$(printf '%s\n' "$worker_line" |
		sed -n 's/.*[[:space:]]max_lateness_ns=\([0-9][0-9]*\).*/\1/p')
	echo "worker=$worker_index cpu=$cpu hist_p99_ns=$p99 max_lateness_ns=$max_lateness"
	worker_index=$((worker_index + 1))
done

event_count_after=$(cat "$module_parameters/mock_provider_event_count")
[ "$event_count_after" = "$event_count_before" ] || \
	fail "mock-provider event count changed during the perf run"
[ "$(cat "$module_parameters/mock_provider_signal_active_event")" = 0 ] || \
	fail "active-event trigger did not stay clean"
[ "$(cat "$module_parameters/mock_provider_route_irq_cpu")" = -1 ] || \
	fail "mock-provider IRQ routing did not stay clean"

echo "PASS: four-CPU mock-device user-oslat p99 threshold $threshold_ns ns"

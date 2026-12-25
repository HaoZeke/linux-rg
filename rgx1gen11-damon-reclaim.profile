# Opt-in DAMON reclaim for the ThinkPad X1 Carbon Gen 11.
# 32 GiB installed, about 30 GiB visible to the kernel.
# This file does not turn reclaim on. enabled=N is the boot state.
# rgx1gen11-damon-reclaim enable is the switch.
#
# Free-memory watermarks are per thousand of MemTotal.
# At 30 GiB visible:
#   high 200 = 20% = 6.0 GiB  (inactive while more than this is free)
#   mid  120 = 12% = 3.6 GiB  (activate at or below this)
#   low   50 =  5% = 1.5 GiB  (back off and leave the rest to LRU reclaim)
# Once active, reclaim keeps running until free memory is above 6.0 GiB
# or below 1.5 GiB.
#
# quota_ms 5 and quota_sz 64 MiB cap one second of work.
# min_age 120000000 us is two minutes, the upstream cold threshold.
# monitor_region 0,0 asks the kernel for every System RAM range.
# addr_unit 1 keeps the byte counters in bytes.

enabled=N
min_age=120000000
quota_ms=5
quota_sz=67108864
quota_reset_interval_ms=1000
quota_mem_pressure_us=0
quota_autotune_feedback=0
autotune_monitoring_intervals=N
wmarks_interval=5000000
wmarks_high=200
wmarks_mid=120
wmarks_low=50
sample_interval=5000
aggr_interval=100000
min_nr_regions=10
max_nr_regions=1000
monitor_region_start=0
monitor_region_end=0
addr_unit=1
skip_anon=N

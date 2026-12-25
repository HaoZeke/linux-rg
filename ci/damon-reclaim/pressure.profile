# Pressure scenario for a 2 GiB KVM guest. This is not the laptop profile.
# The cold buffer is anonymous. The guest has no file-backed page cache.
# Watermarks activate while a large cold buffer still leaves hundreds of
# MiB free. The kernel activates below wmarks_mid, not at it.
# min_age is 3 seconds so one boot can age that buffer.
# Latency samples are paced across the hold and scored from min_age on.
# quota_ms is 100 so pageout can move it during the hold.
# monitor_region 0,0 is every System RAM range, the same convention as
# the laptop profile. enabled=N here; the harness writes Y for one arm.

enabled=N
min_age=3000000
quota_ms=100
quota_sz=268435456
quota_reset_interval_ms=1000
quota_mem_pressure_us=0
quota_autotune_feedback=0
autotune_monitoring_intervals=N
wmarks_interval=1000000
wmarks_high=950
wmarks_mid=900
wmarks_low=100
sample_interval=5000
aggr_interval=100000
min_nr_regions=10
max_nr_regions=1000
monitor_region_start=0
monitor_region_end=0
addr_unit=1
skip_anon=N

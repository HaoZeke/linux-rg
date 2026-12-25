/* CI harness only. Included at the bottom of amd-pstate.c so it can call
 * the static resume, limit and prefcore paths. The MSR write is replaced
 * with a recorder; the clamp itself is the driver's.
 */
static u8 syn_min, syn_des, syn_max;
static int syn_calls;
static int syn_failed;

static int amd_pstate_synthetic_update(struct cpufreq_policy *policy, u8 min_perf,
				       u8 des_perf, u8 max_perf, u8 epp,
				       bool fast_switch)
{
	(void)policy;
	(void)epp;
	(void)fast_switch;
	syn_min = min_perf;
	syn_des = des_perf;
	syn_max = max_perf;
	syn_calls++;
	return 0;
}

static void syn_result(int ok, const char *what)
{
	if (ok)
		pr_crit("amd-pstate synthetic: ok %s\n", what);
	else {
		pr_crit("amd-pstate synthetic: FAIL %s\n", what);
		syn_failed++;
	}
}

static void syn_prepare(struct amd_cpudata *cpudata, struct cpufreq_policy *policy,
			union perf_cached perf)
{
	memset(cpudata, 0, sizeof(*cpudata));
	memset(policy, 0, sizeof(*policy));
	cpudata->cpu = 0;
	cpudata->boost_supported = true;
	cpudata->nominal_freq = 100000;
	cpudata->max_freq = 200000;
	cpudata->policy = CPUFREQ_POLICY_POWERSAVE;
	WRITE_ONCE(cpudata->perf, perf);
	policy->cpu = 0;
	policy->driver_data = cpudata;
}

static int __init amd_pstate_synthetic_limits(void)
{
	struct amd_cpudata cpudata;
	struct cpufreq_policy policy;
	union perf_cached perf = { };
	static struct cpufreq_governor gov = {
		.name = "synthetic",
		.flags = 0,
	};
	u8 expect_max;
	int ret;

	pr_crit("amd-pstate synthetic: harness\n");
	static_call_update(amd_pstate_update_perf, amd_pstate_synthetic_update);

	/* Policy limits, one thread: both versions program the same cache. */
	perf.highest_perf = 255;
	perf.nominal_perf = 166;
	perf.lowest_perf = 1;
	perf.lowest_nonlinear_perf = 20;
	syn_prepare(&cpudata, &policy, perf);
	policy.min = 50000;
	policy.max = 80000;
	amd_pstate_update_min_max_limit(&policy);
	expect_max = freq_to_perf(perf, cpudata.nominal_freq, policy.max);
	syn_result(READ_ONCE(cpudata.perf).max_limit_perf == expect_max &&
		   READ_ONCE(cpudata.max_limit_freq) == policy.max,
		   "limit snapshot matches policy max");

	/* A minimum request above the policy maximum must not raise the max.
	 * highest_perf is 255 and the request asks for all of it. The policy
	 * maximum is 46. Stock raises max to 255. The fix clamps min to 46.
	 */
	perf.min_limit_perf = 16;
	perf.max_limit_perf = 46;
	syn_prepare(&cpudata, &policy, perf);
	cpudata.min_limit_freq = 40000;
	cpudata.max_limit_freq = 40000;
	policy.min = 40000;
	policy.max = 40000;
	policy.governor = &gov;
	syn_calls = 0;
	amd_pstate_adjust_perf(&policy, 100, 100, 100, 100);
	pr_crit("amd-pstate synthetic: adjust min=%u des=%u max=%u calls=%d\n",
		syn_min, syn_des, syn_max, syn_calls);
	syn_result(syn_calls == 1 && syn_min == 46 && syn_des == 46 && syn_max == 46,
		   "adjust keeps the minimum inside the policy maximum");

	/* Resume rounds policy->cur up to 47 while the cached limits are 46.
	 * perf_to_freq(46) is 27711 kHz and freq_to_perf of that is 47.
	 * Stock writes desired 47. The fix clamps it to 46.
	 */
	perf.min_limit_perf = 46;
	perf.max_limit_perf = 46;
	syn_prepare(&cpudata, &policy, perf);
	policy.cur = perf_to_freq(perf, cpudata.nominal_freq, 46);
	cpudata.floor_freq = 0;
	syn_calls = 0;
	ret = amd_pstate_resume(&policy);
	pr_crit("amd-pstate synthetic: resume min=%u des=%u max=%u cur=%u ret=%d calls=%d\n",
		syn_min, syn_des, syn_max, policy.cur, ret, syn_calls);
	syn_result(syn_calls == 1 && syn_min == 46 && syn_des == 46 && syn_max == 46,
		   "resume clamps desired perf to the policy limits");

	ret = amd_prefcore_param("");
	pr_crit("amd-pstate synthetic: prefcore empty ret=%d\n", ret);
	syn_result(ret == 0, "prefcore empty string");

	amd_pstate_prefcore = true;
	ret = amd_prefcore_param("disable");
	pr_crit("amd-pstate synthetic: prefcore disable ret=%d flag=%d\n",
		ret, amd_pstate_prefcore);
	syn_result(ret == 0 && !amd_pstate_prefcore, "prefcore disable");

	/* Same call do_early_param makes for a bare amd_prefcore. A visible
	 * NULL is a compile error under -Werror=nonnull because the body is
	 * inlined into strcmp. Hiding the pointer keeps the call, and stock
	 * still oopses inside strcmp. The fix returns -EINVAL first.
	 */
	{
		char *prefcore = NULL;

		OPTIMIZER_HIDE_VAR(prefcore);
		ret = amd_prefcore_param(prefcore);
	}
	pr_crit("amd-pstate synthetic: prefcore NULL ret=%d\n", ret);
	syn_result(ret == -EINVAL, "prefcore NULL");

	pr_crit("amd-pstate synthetic: %d checks failed\n", syn_failed);
	return 0;
}
late_initcall(amd_pstate_synthetic_limits);

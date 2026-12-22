/*
 * The station's arithmetic behind boot-arg wlan_fast=N (drivers/board/sm7150_wlan_util.h): the traffic class a data frame
 * goes out in, which BSS is picked when one network is on both bands, power save on 5 GHz, and how many spatial streams.
 * Each is checked against the values the driver's frame fields and join must carry; the driver's own loops are not here.
 *
 *   wlan_fast_test SCENARIO
 */
#include <stdio.h>
#include <string.h>

#include "../drivers/board/sm7150_wlan_util.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* data frames: best effort only to a WMM peer after the pairwise key; eapol, multicast and an unkeyed link keep the class never aggregated */
static void
data_class(void)
{
	CHECK(swu_data_tid(true, true, false, false) == SWU_TID_BEST_EFFORT, "unicast, keyed, WMM: %u", swu_data_tid(true, true, false, false));
	CHECK(swu_data_tid(true, true, true, false) == SWU_TID_NON_QOS_MCAST_BCAST, "eapol must not be aggregated");
	CHECK(swu_data_tid(true, true, false, true) == SWU_TID_NON_QOS_MCAST_BCAST, "multicast must not be aggregated");
	CHECK(swu_data_tid(false, true, false, false) == SWU_TID_NON_QOS_MCAST_BCAST, "no key yet");
	CHECK(swu_data_tid(true, false, false, false) == SWU_TID_NON_QOS_MCAST_BCAST, "no WMM");
	CHECK(SWU_TID_NON_QOS_MCAST_BCAST == 16u && SWU_TID_BEST_EFFORT == 0u, "the HTT class numbers");
}

/* the same network on both bands: 5 GHz wins at -70 dBm or better, not weaker; with the preference off the louder wins */
static void
band_choice(void)
{
	CHECK(swu_bss_score(-68, 5180, true) > swu_bss_score(-60, 2437, true), "5 GHz at -68 beats 2.4 GHz at -60");
	CHECK(swu_bss_score(-60, 2437, true) > swu_bss_score(-71, 5180, true), "5 GHz at -71 does not win");
	CHECK(swu_bss_score(-70, 5180, true) == -40, "-70 dBm on 5 GHz: %d", swu_bss_score(-70, 5180, true));
	CHECK(swu_bss_score(-60, 2437, false) > swu_bss_score(-68, 5180, false), "preference off: the louder");
	CHECK(swu_bss_score(-65, 4900, true) == -65, "4900 MHz is not 5 GHz for this purpose");
}

/* power save: as before on 2.4 GHz; off on 5 GHz with the preference; on there without it */
static void
power_save(void)
{
	CHECK(swu_ps_on(1, 2437, true), "2.4 GHz keeps power save");
	CHECK(!swu_ps_on(1, 5180, true), "5 GHz: no power save with the preference");
	CHECK(swu_ps_on(1, 5180, false), "5 GHz: power save without the preference (the old behaviour)");
	CHECK(!swu_ps_on(0, 2437, true) && !swu_ps_on(0, 5180, false), "wifi_ps=0 is off everywhere");
}

/* streams: two only with the boot-arg, two chains reported, and an AP that takes MCS 8..15 */
static void
streams(void)
{
	CHECK(swu_streams(true, 2, true) == 2, "all three say two");
	CHECK(swu_streams(false, 2, true) == 1, "not asked: one");
	CHECK(swu_streams(true, 1, true) == 1, "one chain: one (UNCONFIRMED for davinci)");
	CHECK(swu_streams(true, 2, false) == 1, "the AP takes one: one");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "data_class", data_class }, { "band_choice", band_choice }, { "power_save", power_save }, { "streams", streams },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

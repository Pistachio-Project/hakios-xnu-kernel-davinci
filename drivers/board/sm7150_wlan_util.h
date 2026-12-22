#ifndef SWEET_WLAN_UTIL_H
#define SWEET_WLAN_UTIL_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct swu_assoc {
	uint8_t bssid[6], sa[6];
	uint16_t cap;
	uint8_t ssid[32];
	uint8_t ssid_len;
	const uint8_t *ap_ies;
	size_t ap_ies_len;
	const uint8_t *rsn_ie;
	size_t rsn_ie_len;
	uint8_t nss;                    /* spatial streams we receive: 2 (wlan_fast=4, two chains), else 1 */
	uint16_t ht_cap_info;           /* our HT capabilities (0: the 20 MHz default) */
	const uint8_t *vht_ie;          /* our VHT capabilities element, complete with id and length (NULL: none) */
	size_t vht_ie_len;
};

/* the HT / VHT elements of a beacon, probe response or association response */
struct swu_ap_caps {
	bool ht, vht, ht_w40;                   /* HT capabilities present, VHT capabilities present, HT operation: STA channel width 40 */
	uint8_t ht_sec;                         /* HT operation secondary channel offset: 0 none, 1 above, 3 below */
	uint8_t primary;                        /* HT operation primary channel (0: unknown) */
	uint8_t ht_ampdu;
	uint8_t ht_mcs[16];                     /* supported MCS set */
	uint16_t ht_cap;
	uint8_t vht_width, vht_seg0, vht_seg1;  /* VHT operation: 0 20/40, 1 80 (or 160 / 80+80), 2 160, 3 80+80 */
	bool vht_op;
	uint32_t vht_cap;
	uint16_t vht_rx_map, vht_rx_high, vht_tx_map, vht_tx_high;
};

struct swu_assoc_resp {
	uint16_t cap, status, aid;
	uint8_t rates[32], nrates;
	bool wmm;
	bool ht;
	uint16_t ht_caps;
	uint8_t ht_ampdu;
	struct swu_ap_caps caps;
};

struct swu_wpa_ops {
	void (*tx)(void *arg, const uint8_t *eapol, size_t len);
	int (*key)(void *arg, int pairwise, unsigned idx, const uint8_t *key, size_t len);
	void (*done)(void *arg, int status);
	void (*random)(uint8_t *buf, size_t len);
};

struct swu_wpa {
	const struct swu_wpa_ops *ops;
	void *arg;
	uint8_t pmk[32], aa[6], spa[6], anonce[32], snonce[32], ptk[48], replay[8], gtk[32], rsn[64];
	size_t rsn_len;
	unsigned gtk_len, gtk_idx, rx, rekeys;
	int state;                      /* 0 idle, 1 message 2 sent, 2 message 4 sent */
	bool have_ptk;
};

void swu_hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, uint8_t out[20]);
const uint8_t *swu_ie_find(const uint8_t *ies, size_t len, uint8_t id);
size_t swu_auth_req(uint8_t *f, size_t size, const uint8_t bssid[6], const uint8_t sa[6]);
size_t swu_deauth(uint8_t *f, size_t size, const uint8_t bssid[6], const uint8_t sa[6], uint16_t reason);
size_t swu_build_rsn(uint8_t *out, uint8_t group_type);
extern int swu_no_ht;
void swu_ap_parse(const uint8_t *ies, size_t len, struct swu_ap_caps *c);
size_t swu_assoc_req(uint8_t *f, size_t size, const struct swu_assoc *a);
int swu_auth_resp(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t me[6], uint16_t *status);
int swu_assoc_resp(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t me[6], struct swu_assoc_resp *r);
int swu_kicked(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t me[6], uint16_t *reason);
size_t swu_eth_to_nwifi(const uint8_t *eth, size_t len, const uint8_t bssid[6], uint8_t *out, size_t size);
size_t swu_nwifi_to_eth(const uint8_t *f, size_t len, uint8_t *eth, size_t size);
void swu_wpa_start(struct swu_wpa *w, const struct swu_wpa_ops *ops, void *arg, const uint8_t pmk[32], const uint8_t aa[6],
    const uint8_t spa[6], const uint8_t *sta_rsn, size_t sta_rsn_len);
void swu_wpa_stop(struct swu_wpa *w);
int swu_wpa_rx(struct swu_wpa *w, const uint8_t *f, size_t len);

/*
 * The station's choices that are arithmetic, held by workbench/wlan_fast_test.c. drivers/board/sm7150_mpss.c uses them behind
 * boot-arg wlan_fast=N (bit 1: data class and the 5 GHz preference; bit 2 is the same bits for power save; bit 4: two streams).
 */
#define SWU_TID_BEST_EFFORT         0u      /* ath10k_htt_tx_get_tid: aggregated (A-MPDU) when the firmware does it */
#define SWU_TID_NON_QOS_MCAST_BCAST 16u     /* HTT_DATA_TX_EXT_TID_NON_QOS_MCAST_BCAST: never aggregated */

/* the traffic class of a data frame: best effort for unicast to a WMM peer once the pairwise key is in, else the class never aggregated (sunfish 8691e0f4) */
static inline unsigned
swu_data_tid(bool ptk_installed, bool wmm, bool eapol, bool multicast)
{
	return ptk_installed && wmm && !eapol && !multicast ? SWU_TID_BEST_EFFORT : SWU_TID_NON_QOS_MCAST_BCAST;
}

/* the score a scanned BSS is picked by: 5 GHz gets 30 dB more while it is heard at -70 dBm or better (2.4 GHz is nearly always the louder) */
static inline int
swu_bss_score(int rssi, unsigned mhz, bool prefer5)
{
	return rssi + (prefer5 && mhz > 4900 && rssi >= -70 ? 30 : 0);
}

/* power save once associated: the station's boot-arg wifi_ps (1 by default) but not on 5 GHz when prefer5 says the AP never sees it sleep */
static inline bool
swu_ps_on(unsigned wifi_ps, unsigned mhz, bool prefer5)
{
	return wifi_ps != 0 && (mhz < 4900 || !prefer5);
}

/* spatial streams: 2 only when asked, the chip reports two chains, and the AP takes two (its HT or VHT MCS sets) */
static inline unsigned
swu_streams(bool asked, unsigned chains, bool ap_two)
{
	return asked && chains >= 2 && ap_two ? 2 : 1;
}
#endif

/*
 * The cell probe (boot-arg cell_probe=1, sm7150_mpss.c): what the modem announces, its firmware revision, its operating
 * mode and whether a SIM is there, from requests that only ask. Pure parsing and the list of what may be sent, so the
 * host tests compile it (workbench/cell_probe_test.c). The modem's answers are not trusted: every length is checked
 * against what arrived.
 *
 * Where the numbers come from: libqmi's service definitions (gitlab.freedesktop.org/mobile-broadband/libqmi,
 * data/qmi-service-dms.json and src/libqmi-glib/qmi-enums-uim.h): DMS Get Revision 0x0023 (output TLV 0x01, a string),
 * DMS Get Operating Mode 0x002d (output TLV 0x01, the mode), UIM Get Card Status 0x002f, card states 0 absent, 1 present,
 * 2 error. The service ids (DMS 2, UIM 11) and the card status layout (TLV 0x10: four 16-bit indices, the slot count, then
 * each slot's card state first) are those drivers/board/mpss.c reads for the SM7325 (its UIM section). The Qualcomm
 * headers are not in this tree: all of it is UNCONFIRMED against them. The result TLV 0x02 (result, error) is read as
 * sweet_dms_handle in sm7150_mpss.c reads it. Operating modes that do not transmit: 1 low power, 3 offline, 6 persistent
 * low power (the numbering of the comment above sweet_dms_handle). Mode 2 (factory test, libqmi qmi-enums-dms.h:203) is what
 * davinci reads, even after the low-power request; its meaning is UNCONFIRMED, so the probe reads at it only then (see
 * cell_probe_mode_ready).
 *
 * The phone's own IMEI is asked for and logged at the user's wish (2026-12-23), to compare it with Android's before the radio
 * is ever let online: DMS Get IDs 0x0025, output TLV 0x11, a string (libqmi, as above). No other identity (IMSI, ICCID, phone
 * number, cell) is asked for: the probe sends these four requests.
 */
#ifndef HAKIOS_CELL_PROBE_H
#define HAKIOS_CELL_PROBE_H

#include <stdbool.h>
#include <stdint.h>

#define CELL_QMI_DMS                    2
#define CELL_QMI_UIM                    11
#define CELL_DMS_GET_REVISION           0x0023
#define CELL_DMS_GET_IDS                0x0025
#define CELL_DMS_GET_OPERATING_MODE     0x002d
#define CELL_UIM_GET_CARD_STATUS        0x002f
/* shortcut: the log keeps 64 service ids; a 65th is not kept (davinci announces 41). Upgrade if a modem announces more. */
#define CELL_SERVICES_MAX               64
/* shortcut: the log lists 8 SIM slots; a modem with more is cut there. Upgrade if a phone has more. */
#define CELL_SLOTS_MAX                  8

/* The only requests the probe may send: each one asks, none sets anything. */
static inline bool
cell_probe_may_send(uint32_t service, uint16_t msg)
{
	return (service == CELL_QMI_DMS && (msg == CELL_DMS_GET_OPERATING_MODE || msg == CELL_DMS_GET_REVISION ||
	    msg == CELL_DMS_GET_IDS)) ||
	    (service == CELL_QMI_UIM && msg == CELL_UIM_GET_CARD_STATUS);
}

/* A mode that does not transmit: 1 low power, 3 offline, 6 persistent low power. -1 (not read) is not one. */
static inline bool
cell_probe_mode_quiet(int mode)
{
	return mode == 1 || mode == 3 || mode == 6;
}

/* The modes the probe reads at: the quiet ones, and factory test (2) once the low-power request has been made and the mode
 * read again (phase 4), or with dms_lpm off. Online (0), resetting (4), shutting down (5), mode-only LPM (7) and not read (-1)
 * are refused. */
static inline bool
cell_probe_mode_ready(int mode, bool dms_lpm, unsigned lpm_phase)
{
	return cell_probe_mode_quiet(mode) || (mode == 2 && (!dms_lpm || lpm_phase == 4));
}

/* The value of the TLV of this type in a response (a 7-byte header, then type, 16-bit length, value), or NULL. A TLV that
 * runs past the message is refused. */
static inline const uint8_t *
cell_tlv(const uint8_t *p, uint32_t len, uint8_t type, uint32_t *n)
{
	for (uint32_t at = 7; at + 3 <= len;) {
		uint32_t m = (uint32_t)(p[at + 1] | p[at + 2] << 8);

		if (at + 3 + m > len) {
			return NULL;
		}
		if (p[at] == type) {
			*n = m;
			return p + at + 3;
		}
		at += 3 + m;
	}
	return NULL;
}

/* The result TLV (0x02): the result and the error code, 16 bits each. False when there is none. */
static inline bool
cell_result(const uint8_t *p, uint32_t len, uint16_t *result, uint16_t *error)
{
	uint32_t n = 0;
	const uint8_t *v = cell_tlv(p, len, 0x02, &n);

	if (v == NULL || n < 4) {
		return false;
	}
	*result = (uint16_t)(v[0] | v[1] << 8);
	*error = (uint16_t)(v[2] | v[3] << 8);
	return true;
}

/* A string TLV (DMS Get Revision 0x01, Get IDs' IMEI 0x11): the string up to its end or its first zero, anything that cannot be printed as '?'. It fills
 * out (cap bytes, always zero-ended) and returns its length; 0 when the TLV is missing or empty. */
static inline unsigned
cell_string(const uint8_t *p, uint32_t len, uint8_t type, char *out, unsigned cap)
{
	uint32_t n = 0;
	const uint8_t *v;
	unsigned k = 0;

	if (cap == 0) {
		return 0;
	}
	out[0] = 0;
	v = cell_tlv(p, len, type, &n);
	if (v == NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < n && v[i] != 0 && k + 1 < cap; i++, k++) {
		out[k] = (v[i] >= 0x20 && v[i] < 0x7f) ? (char)v[i] : '?';
	}
	out[k] = 0;
	return k;
}

/* UIM Get Card Status, TLV 0x10: the card state of each slot in order (0 absent, 1 present, 2 error) into state, up to cap
 * entries; a slot the answer is cut before stays -1. Returns the slot count the modem reports, or -1 when the TLV is missing or
 * has no count. Layout as drivers/board/mpss.c reads it: four 16-bit indices, the count (byte 8), then per slot 6 bytes (card
 * state, UPIN state and retries, PUK retries, error, application count), and per application 7 bytes, its AID, then 7 more. */
static inline int
cell_card_states(const uint8_t *p, uint32_t len, int *state, unsigned cap)
{
	uint32_t n = 0, at = 9;
	const uint8_t *v = cell_tlv(p, len, 0x10, &n);
	unsigned slots;

	for (unsigned i = 0; i < cap; i++) {
		state[i] = -1;
	}
	if (v == NULL || n < 9) {
		return -1;
	}
	slots = v[8];
	for (unsigned slot = 0; slot < slots && at + 6 <= n; slot++) {
		unsigned apps = v[at + 5];

		if (slot < cap) {
			state[slot] = v[at];
		}
		at += 6;
		for (unsigned a = 0; a < apps && at + 7 <= n; a++) {
			at += 7 + v[at + 6] + 7;
		}
	}
	return (int)slots;
}

/* What the log says of the SIM: yes or no, and an error when the card reports one. Never the card's identity. */
static inline const char *
cell_sim_text(int state)
{
	switch (state) {
	case 0:
		return "no";
	case 1:
		return "yes";
	case 2:
		return "card error";
	default:
		return "not read";
	}
}

/* Adds a service id the modem announced, once. Returns the new count; a full list keeps its count. */
static inline unsigned
cell_note_service(uint32_t *list, unsigned count, uint32_t service)
{
	for (unsigned i = 0; i < count; i++) {
		if (list[i] == service) {
			return count;
		}
	}
	if (count < CELL_SERVICES_MAX) {
		list[count++] = service;
	}
	return count;
}

#endif /* HAKIOS_CELL_PROBE_H */

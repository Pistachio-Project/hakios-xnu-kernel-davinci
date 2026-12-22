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
 * low power (the numbering of the comment above sweet_dms_handle).
 *
 * Nothing here asks for an identity (IMEI, IMSI, ICCID, phone number, cell): the probe sends the three requests above.
 */
#ifndef HAKIOS_CELL_PROBE_H
#define HAKIOS_CELL_PROBE_H

#include <stdbool.h>
#include <stdint.h>

#define CELL_QMI_DMS                    2
#define CELL_QMI_UIM                    11
#define CELL_DMS_GET_REVISION           0x0023
#define CELL_DMS_GET_OPERATING_MODE     0x002d
#define CELL_UIM_GET_CARD_STATUS        0x002f
/* shortcut: the log lists 16 service ids; a 17th is not kept. Upgrade if a modem announces more. */
#define CELL_SERVICES_MAX               16

/* The only requests the probe may send: each one asks, none sets anything. */
static inline bool
cell_probe_may_send(uint32_t service, uint16_t msg)
{
	return (service == CELL_QMI_DMS && (msg == CELL_DMS_GET_OPERATING_MODE || msg == CELL_DMS_GET_REVISION)) ||
	    (service == CELL_QMI_UIM && msg == CELL_UIM_GET_CARD_STATUS);
}

/* A mode that does not transmit: 1 low power, 3 offline, 6 persistent low power. -1 (not read) is not one. */
static inline bool
cell_probe_mode_quiet(int mode)
{
	return mode == 1 || mode == 3 || mode == 6;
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

/* DMS Get Revision, TLV 0x01: the string up to its end or its first zero, anything that cannot be printed as '?'. It fills
 * out (cap bytes, always zero-ended) and returns its length; 0 when the TLV is missing or empty. */
static inline unsigned
cell_revision(const uint8_t *p, uint32_t len, char *out, unsigned cap)
{
	uint32_t n = 0;
	const uint8_t *v;
	unsigned k = 0;

	if (cap == 0) {
		return 0;
	}
	out[0] = 0;
	v = cell_tlv(p, len, 0x01, &n);
	if (v == NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < n && v[i] != 0 && k + 1 < cap; i++, k++) {
		out[k] = (v[i] >= 0x20 && v[i] < 0x7f) ? (char)v[i] : '?';
	}
	out[k] = 0;
	return k;
}

/* UIM Get Card Status, TLV 0x10: the first slot's card state (0 absent, 1 present, 2 error), or -1 when the TLV is missing or
 * too short for a slot count of at least one and that slot's state (four 16-bit indices, the count, then the states). */
static inline int
cell_card_state(const uint8_t *p, uint32_t len)
{
	uint32_t n = 0;
	const uint8_t *v = cell_tlv(p, len, 0x10, &n);

	if (v == NULL || n < 10 || v[8] == 0) {
		return -1;
	}
	return v[9];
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

/* Pure HFI 1.x packet builders used by the opt-in encoder probe. */
#ifndef HAKIOS_VENUS_HFI_ENCODE_H
#define HAKIOS_VENUS_HFI_ENCODE_H
#include <stdint.h>

static inline void
venus_enc_session_init(uint32_t packet[5], uint32_t session, uint32_t domain, uint32_t codec)
{
	packet[0] = 20;
	packet[1] = 0x10007u;
	packet[2] = session;
	packet[3] = domain;
	packet[4] = codec;
}

static inline void
venus_enc_set_property(uint32_t packet[8], uint32_t session, uint32_t property, uint32_t a, uint32_t b,
    uint32_t c, unsigned body_words)
{
	packet[0] = 20 + 4 * body_words;
	packet[1] = 0x11001u;
	packet[2] = session;
	packet[3] = 1;
	packet[4] = property;
	packet[5] = a;
	packet[6] = b;
	packet[7] = c;
}

/* HFI 1.x session_set_property: one property id followed by its packed payload. */
static inline unsigned
venus_enc_property_packet(uint32_t packet[8], uint32_t session, uint32_t property,
    const uint32_t *value, unsigned value_words)
{
	packet[0] = (4u * (4u + value_words + 1u));
	packet[1] = 0x11001u;
	packet[2] = session;
	packet[3] = 1;
	packet[4] = property;
	for (unsigned i = 0; i < value_words; i++) packet[5 + i] = value[i];
	return 5u + value_words;
}

/* HFI_MSG_SESSION_PROPERTY_INFO for HFI_PROPERTY_PARAM_BUFFER_REQUIREMENTS. */
static inline unsigned
venus_enc_buffer_requirement_count(const uint32_t *words, unsigned word_count)
{
	if (word_count < 5 || words[1] != 0x221009u || words[4] != 0x202001u ||
	    words[0] % 4u != 0 || words[0] / 4u != word_count || (word_count - 5u) % 8u != 0) return 0;
	return (word_count - 5u) / 8u;
}

#endif

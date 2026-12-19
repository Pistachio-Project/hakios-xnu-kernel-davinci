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

#endif

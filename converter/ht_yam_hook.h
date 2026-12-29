/* Functions ht.cmake adds to a copy of Highly Theoretical's yam.c (SCSP and
   AICA) for ssf_in.cpp. */
#ifndef CONV_HT_YAM_HOOK_H
#define CONV_HT_YAM_HOOK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Called after a key-on starts an idle slot, and for each slot register store. */
extern void (*conv_yam_keyon_hook)(void *context, void *yam, int slot);
extern void (*conv_yam_store_hook)(void *context, void *yam);
extern void *conv_yam_keyon_context;
/* Slots left out of the dry mix (debugging). */
extern uint64_t conv_yam_mute;

struct conv_yam_slot
{
	uint32_t sampleaddr;      /* byte address in sound RAM */
	int32_t loopstart, loopend;  /* in samples */
	uint16_t fns, envlevel;   /* envlevel: attenuation, 0x3C0 and up is silent */
	uint16_t attenuation;     /* TL and envelope as yam.c applies them (without LFO) */
	uint8_t pcms;             /* 0 PCM16, 1 PCM8, 2 ADPCM (AICA), 3 ADPCM stream */
	uint8_t looptype;         /* 0 none, 1 forward, 2 backward, 3 ping-pong */
	uint8_t envstate;         /* 0 attack, 1 decay, 2 sustain, 3 release */
	uint8_t oct, tl, disdl, dipan, ssctl;
	uint8_t plfos, alfos, mdl, voff, lpoff;
	uint8_t sounding;         /* the sampler runs and the envelope is audible */
	uint8_t mono, mvol;
	uint8_t lfof, plfows, alfows;
	uint32_t lfophase;
};

uint32_t conv_yam_odometer(void *yam);
int conv_yam_slots(void *yam);
void conv_yam_get_slot(void *yam, int slot, struct conv_yam_slot *out);
/* Decode the slot's sample from its start to the loop end into out (count
   samples at most). Returns the number of samples. */
int conv_yam_cut(void *yam, int slot, int16_t *out, int count);

#ifdef __cplusplus
}
#endif

#endif

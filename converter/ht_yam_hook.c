/* Converter hooks, appended to a copy of Highly Theoretical's yam.c by
   ht.cmake (see ht_yam_hook.h). */
#include "ht_yam_hook.h"

void (*conv_yam_keyon_hook)(void *context, void *yam, int slot) = 0;
void (*conv_yam_store_hook)(void *context, void *yam) = 0;
void *conv_yam_keyon_context = 0;
uint64_t conv_yam_mute = 0;

static int conv_yam_muted(struct YAM_STATE *state, struct YAM_CHAN *chan) {
  return (conv_yam_mute >> (chan - state->chan)) & 1;
}

static void conv_yam_store(void *state, unsigned int a) {
  /* Slot registers only: timers and interrupts tick by themselves. */
  if(conv_yam_store_hook && (YAMSTATE->version == 1 ? (a & 0xFFE) < 0x400u : (a & 0xFFFC) < 0x2000u)) conv_yam_store_hook(conv_yam_keyon_context, state);
}

static void conv_yam_keyon(struct YAM_STATE *state, int ch) {
  struct YAM_CHAN *chan = state->chan + ch;
  const int idle = chan->envstate == 3;
  keyon(chan);
  if(idle && conv_yam_keyon_hook) conv_yam_keyon_hook(conv_yam_keyon_context, state, ch);
}

uint32_t conv_yam_odometer(void *state) {
  return YAMSTATE->odometer;
}

int conv_yam_slots(void *state) {
  return YAMSTATE->version == 1 ? 32 : 64;
}

void conv_yam_get_slot(void *state, int ch, struct conv_yam_slot *out) {
  struct YAM_CHAN *chan = YAMSTATE->chan + ch;
  uint32 att = ((uint32)(chan->tl)) << 2;
  att += ((uint32)(chan->envlevel)) & ((uint32)(chan->envlevelmask[chan->envstate & 3]));
  out->sampleaddr = chan->sampleaddr;
  out->loopstart = chan->loopstart;
  out->loopend = chan->loopend;
  out->fns = chan->fns;
  out->envlevel = chan->envlevel;
  out->attenuation = (uint16_t)att;
  out->pcms = chan->pcms;
  out->looptype = chan->sampler_looptype;
  out->envstate = chan->envstate;
  out->oct = chan->oct;
  out->tl = chan->tl;
  out->disdl = chan->disdl;
  out->dipan = chan->dipan;
  out->ssctl = chan->ssctl;
  out->plfos = chan->plfos;
  out->alfos = chan->alfos;
  out->mdl = YAMSTATE->version == 1 ? chan->mdl : 0;
  out->voff = chan->voff;
  out->lpoff = YAMSTATE->version == 1 ? 1 : chan->lpoff;
  out->sounding = chan->sampler_dir != 0 && chan->envlevel < 0x3C0;
  out->mono = YAMSTATE->mono;
  out->mvol = YAMSTATE->mvol;
  out->lfof = chan->lfof;
  out->plfows = chan->plfows;
  out->alfows = chan->alfows;
  out->lfophase = chan->lfophase;
}

int conv_yam_cut(void *state, int ch, int16_t *out, int count) {
  /* The sample reads of readnextsample(), from position 0 to the loop end. */
  struct YAM_CHAN *chan = YAMSTATE->chan + ch;
  sint32 step = 0x7F, prev = 0;
  int n = chan->loopend, i;
  if(n > count) n = count;
  for(i = 0; i < n; i++) {
    sint32 s = 0;
    switch(chan->pcms) {
    case 0:
      s = *(sint16*)(((sint8*)(YAMSTATE->ram_ptr)) + (((chan->sampleaddr + 2 * i) ^ (YAMSTATE->mem_word_address_xor)) & (YAMSTATE->ram_mask)));
      s ^= chan->sampler_invert;
      break;
    case 1:
      s = *(sint8*)(((sint8*)(YAMSTATE->ram_ptr)) + (((chan->sampleaddr + i) ^ (YAMSTATE->mem_byte_address_xor)) & (YAMSTATE->ram_mask)));
      s ^= chan->sampler_invert >> 8;
      s <<= 8;
      break;
    case 2:
      s = *(uint8*)(((uint8*)(YAMSTATE->ram_ptr)) + (((chan->sampleaddr + (i >> 1)) ^ (YAMSTATE->mem_byte_address_xor)) & (YAMSTATE->ram_mask)));
      s >>= 4 * (i & 1);
      s &= 0xF;
      { sint32 o = (step * adpcmdiff[s & 7]) / 8;
        if(o > 0x7FFF) o = 0x7FFF;
        o *= 1 - ((s >> 2) & 2);
        o += prev;
        if(o > 0x7FFF) o = 0x7FFF;
        if(o < -0x8000) o = -0x8000;
        step = (step * adpcmscale[s & 7]) >> 8;
        if(step > 0x6000) step = 0x6000;
        if(step < 0x007F) step = 0x007F;
        prev = o;
        s = o;
      }
      break;
    default:
      s = 0;
      break;
    }
    if(s > 0x7FFF) s = 0x7FFF;
    if(s < -0x8000) s = -0x8000;
    out[i] = (int16_t)s;
  }
  return n;
}

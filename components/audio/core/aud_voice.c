// Voices: allocation (FR-9), the layered parameters (FR-24), envelopes,
// oscillators, the filter and the sampler, rendered a segment at a time.
//
// A segment is at most AUD_CHUNK (64) frames and ends early at an event or a
// tick with work, so events land on their sample. Parameters are worked out
// once per segment and gains ramp linearly across it, so nothing clicks
// (FR-26).

#include <string.h>
#include "aud_int.h"
#include "aud_tables.h"

static inline int32_t sine_at(uint32_t ph)
{
    uint32_t i = ph >> 24, f = (ph >> 8) & 0xFFFF;
    int32_t a = aud_sine[i], b = aud_sine[i + 1];
    return a + (((b - a) * (int32_t)f) >> 16);
}

// ---------------------------------------------------------------------------
// Parameters: patch, then channel, then note (FR-24, FR-25)

int32_t aud_eff(const aud_engine_t *e, const aud_voice_t *v, int p)
{
    const aud_chan_t *c = &e->chans[v->ch];
    uint32_t bit = 1u << p;
    int32_t val = (v->note_set & bit) ? v->note_abs[p] : (c->chan_set & bit) ? c->chan_abs[p] : v->patch.p[p];
    bool mult = aud_param_mult_kind(p);
    if (mult) {
        val = (int32_t)(((int64_t)val * c->chan_rel[p]) >> 16);
    } else {
        val += c->chan_rel[p];
    }
    if (c->ptarget == p && c->pamount) {
        int32_t pr = v->pressure;
        int32_t cp = c->chan_pressure * 516;            // 127 -> ~1.0
        if (cp > pr) {
            pr = cp;
        }
        int32_t amt = aud_mul16(c->pamount, pr);
        val = mult ? (int32_t)(((int64_t)val * (AUD_ONE + amt)) >> 16) : val + amt;
    }
    switch (p) {
    case AUD_P_VIB_DEPTH:
        val += c->mod * (AUD_ONE / 2) / 127;            // the mod wheel adds up to half a semitone (FR-13)
        break;
    case AUD_P_VOLUME:
        if (c->soft) {
            val >>= 1;                                  // soft pedal: about -6 dB
        }
        break;
    case AUD_P_CUTOFF:
        if (c->soft) {
            val -= AUD_ONE / 20;
        }
        break;
    }
    return aud_param_clamp(p, val);
}

// ---------------------------------------------------------------------------
// Envelope

int32_t aud_eff_attack(const aud_engine_t *e, const aud_voice_t *v)
{
    int32_t a = aud_eff(e, v, AUD_P_ATTACK), d = aud_eff(e, v, AUD_P_DECAY);
    aud_balance(aud_eff(e, v, AUD_P_BALANCE), &a, &d);
    return a;
}

int32_t aud_eff_decay(const aud_engine_t *e, const aud_voice_t *v)
{
    int32_t a = aud_eff(e, v, AUD_P_ATTACK), d = aud_eff(e, v, AUD_P_DECAY);
    aud_balance(aud_eff(e, v, AUD_P_BALANCE), &a, &d);
    return d;
}

static int32_t env_rate(const aud_engine_t *e, int32_t ms, int32_t min_ms)
{
    if (ms < min_ms) {
        ms = min_ms;
    }
    uint32_t n = aud_ms_samples(e->rate, (uint32_t)ms);
    return AUD_ENV_ONE / (int32_t)(n ? n : 1);
}

static void enter_decay(aud_engine_t *e, aud_voice_t *v)
{
    v->env = ENV_DECAY;
    v->rate = env_rate(e, aud_eff_decay(e, v), 1);
}

static void env_advance(aud_engine_t *e, aud_voice_t *v, int n)
{
    while (n > 0) {
        switch (v->env) {
        case ENV_ATTACK: {
            int32_t need = (AUD_ENV_ONE - v->level + v->rate - 1) / v->rate;
            if (need <= n) {
                v->level = AUD_ENV_ONE;
                n -= need;
                enter_decay(e, v);
            } else {
                v->level += v->rate * n;
                n = 0;
            }
            break;
        }
        case ENV_DECAY: {
            int32_t sus = aud_eff(e, v, AUD_P_SUSTAIN) << 8;
            if (v->level <= sus) {
                v->env = ENV_SUSTAIN;
                break;
            }
            int32_t need = (v->level - sus + v->rate - 1) / v->rate;
            if (need <= n) {
                v->level = sus;
                v->env = ENV_SUSTAIN;
                n = 0;
            } else {
                v->level -= v->rate * n;
                n = 0;
            }
            break;
        }
        case ENV_SUSTAIN: {
            // Follows sustain changes at the decay rate, so they never click.
            int32_t sus = aud_eff(e, v, AUD_P_SUSTAIN) << 8;
            int32_t d = v->rate * n;
            v->level = v->level > sus ? (v->level - d < sus ? sus : v->level - d)
                                      : (v->level + d > sus ? sus : v->level + d);
            if (sus == 0 && v->level == 0) {
                v->env = ENV_OFF;
            }
            n = 0;
            break;
        }
        case ENV_RELEASE:
        case ENV_KILL:
            if (v->level <= v->rate * n) {
                v->level = 0;
                v->env = ENV_OFF;
            } else {
                v->level -= v->rate * n;
            }
            n = 0;
            break;
        default:
            n = 0;
        }
    }
}

// ---------------------------------------------------------------------------
// Ramps (FR-33): move one note-layer value over a time, in the mixer.

void aud_voice_clear_ramps(aud_engine_t *e, aud_voice_t *v)
{
    for (int i = 0; i < AUD_RAMPS_VOICE; i++) {
        if (v->ramps[i].param != 0xFF) {
            v->ramps[i].param = 0xFF;
            e->ramps_total--;
        }
    }
    v->nramps = 0;
}

static void ramps_advance(aud_engine_t *e, aud_voice_t *v, int n)
{
    for (int i = 0; i < AUD_RAMPS_VOICE && v->nramps; i++) {
        aud_ramp_t *r = &v->ramps[i];
        if (r->param == 0xFF) {
            continue;
        }
        r->done += (uint32_t)n;
        if (r->done >= r->total) {
            v->note_abs[r->param] = r->to;
            r->param = 0xFF;
            v->nramps--;
            e->ramps_total--;
        } else {
            v->note_abs[r->param] = r->from + (int32_t)(((int64_t)(r->to - r->from) * r->done) / r->total);
        }
    }
}

static int32_t base_value(const aud_engine_t *e, const aud_voice_t *v, int p)
{
    const aud_chan_t *c = &e->chans[v->ch];
    return (v->note_set & (1u << p)) ? v->note_abs[p] : (c->chan_set & (1u << p)) ? c->chan_abs[p] : v->patch.p[p];
}

static void cancel_ramp(aud_engine_t *e, aud_voice_t *v, int p)
{
    for (int i = 0; i < AUD_RAMPS_VOICE; i++) {
        if (v->ramps[i].param == p) {
            v->ramps[i].param = 0xFF;
            v->nramps--;
            e->ramps_total--;
        }
    }
}

void aud_voice_param(aud_engine_t *e, aud_voice_t *v, int p, int32_t value)
{
    cancel_ramp(e, v, p);
    v->note_abs[p] = aud_param_clamp(p, value);
    v->note_set |= 1u << p;
    if ((p == AUD_P_ATTACK || p == AUD_P_DECAY || p == AUD_P_BALANCE) && v->env == ENV_ATTACK && v->age == 0 && !v->pend) {
        // A note's own attack arrives just after the voice started (the item's parameters are set on the
        // voice it got): the ramp was timed with the patch's attack, so re-time it before the first block.
        v->rate = env_rate(e, aud_eff_attack(e, v), AUD_MIN_ATTACK_MS);
    }
}

void aud_voice_ramp(aud_engine_t *e, aud_voice_t *v, int p, int32_t value, uint32_t ms)
{
    cancel_ramp(e, v, p);
    uint32_t total = aud_ms_samples(e->rate, ms);
    if (!total) {
        aud_voice_param(e, v, p, value);
        return;
    }
    if (v->nramps >= AUD_RAMPS_VOICE || e->ramps_total >= AUD_RAMPS_TOTAL) {
        atomic_fetch_add(&e->c_ramps, 1);
        return;
    }
    for (int i = 0; i < AUD_RAMPS_VOICE; i++) {
        aud_ramp_t *r = &v->ramps[i];
        if (r->param == 0xFF) {
            r->from = base_value(e, v, p);
            r->to = aud_param_clamp(p, value);
            r->total = total;
            r->done = 0;
            r->param = (uint8_t)p;
            v->nramps++;
            e->ramps_total++;
            v->note_abs[p] = r->from;
            v->note_set |= 1u << p;
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Starting and stopping notes

aud_voice_t *aud_voice_find(aud_engine_t *e, uint32_t serial)
{
    if (!serial) {
        return NULL;
    }
    for (int i = 0; i < AUD_VOICES; i++) {
        aud_voice_t *v = &e->voices[i];
        if (v->serial == serial && (v->env != ENV_OFF || v->pend)) {
            return v;
        }
    }
    return NULL;
}

static const aud_sample_t *pick_sample(const aud_engine_t *e, int bank, int note, int vel, int layer)
{
    const aud_cold_t *c = e->cold;
    int n = atomic_load_explicit(&((aud_cold_t *)c)->bank_count[bank], memory_order_acquire);
    const aud_sample_t *any = NULL;
    for (int i = 0; i < n; i++) {
        const aud_sample_t *s = &c->banks[bank].s[i];
        if (note < s->key_lo || note > s->key_hi || vel < s->vel_lo || vel > s->vel_hi) {
            continue;
        }
        if (layer < 0 ? s->layer == 0 : s->layer == layer) {
            return s;
        }
        if (!any) {
            any = s;
        }
    }
    return any;
}

// Copy the channel's instrument into the voice and start its envelope from
// the voice's current level (0 for a fresh voice: no click either way).
static bool voice_begin(aud_engine_t *e, aud_voice_t *v)
{
    aud_chan_t *c = &e->chans[v->ch];
    uint16_t m = aud_chan_instr(e, c);
    if (m & H_PATCH) {
        v->patch = e->cold->patches[m & 0xFF];
        v->smp = NULL;
        v->is_sample = 0;
        v->wave = v->patch.wave;
        if (c->variation != 0xFF) {
            v->wave = (uint8_t)(c->variation * AUD_WAVE_COUNT / 128);
        }
        if (c->wave_override != 0xFF) {
            v->wave = c->wave_override;
        }
    } else if (m & H_BANK) {
        const aud_sample_t *s = pick_sample(e, m & 0xFF, v->note, v->vel, c->variation == 0xFF ? -1 : c->variation >> 4);
        if (!s) {
            return false;
        }
        aud_patch_default(&v->patch);
        v->patch.p[AUD_P_VOLUME] = s->volume;
        v->patch.p[AUD_P_ATTACK] = s->adsr[0];
        v->patch.p[AUD_P_DECAY] = s->adsr[1];
        v->patch.p[AUD_P_SUSTAIN] = s->adsr[2];
        v->patch.p[AUD_P_RELEASE] = s->adsr[3];
        v->smp = s;
        v->is_sample = 1;
    } else {
        return false;
    }
    if (c->filter_override != 0xFF) {
        v->patch.filter = c->filter_override;
    }
    if (c->fm_mode_override != 0xFF) {
        v->patch.fm_mode = c->fm_mode_override;
    }
    if (c->lfo_targets_override != 0xFF) {
        v->patch.lfo_targets = c->lfo_targets_override;
    }
    if (c->key_track_override >= 0) {
        v->patch.key_track = c->key_track_override;
    }
    v->phase = v->frac = 0;
    v->noise = 0xACE1u ^ v->note;
    v->noise_ph = 0;
    v->noise_type = v->patch.noise < AUD_NOISE_COUNT ? v->patch.noise : AUD_NOISE_WHITE;
    if (c->noise_override != 0xFF) {
        v->noise_type = c->noise_override;
    }
    for (int i = 0; i < 6; i++) {
        v->nz[i] = 0;
    }
    if (v->noise_type == AUD_NOISE_DIGITAL) {
        v->noise = 1;                   // the seed that lands on the 93-step loop
    }
    v->lp = v->bp = 0;
    v->tilt_prev = 0;
    v->damp_level = 0;
    v->damp_a = 0;
    v->damp_y = 0;
    v->fm_phase = 0;
    v->fm_dev = 0;
    v->harm = 0;
    v->fm_ratio = AUD_ONE;
    v->age = 0;
    v->env = ENV_ATTACK;
    v->rate = env_rate(e, aud_eff_attack(e, v), AUD_MIN_ATTACK_MS);
    v->order = ++e->voice_order;
    // Portamento (CC 5, 65, 84)
    v->glide = 0;
    int32_t porta = aud_eff(e, v, AUD_P_PORTA);
    uint8_t src = c->porta_src != 0xFF ? c->porta_src : c->last_note;
    if ((c->porta_on || c->porta_src != 0xFF) && porta > 0 && src != 0xFF && src != v->note) {
        v->glide = ((int32_t)src - v->note) * 256;
        uint32_t ns = aud_ms_samples(e->rate, (uint32_t)porta);
        int32_t g = v->glide < 0 ? -v->glide : v->glide;
        v->glide_step = (int32_t)(((int64_t)g << 8) / (ns ? ns : 1));
        if (!v->glide_step) {
            v->glide_step = 1;
        }
    }
    c->porta_src = 0xFF;
    c->last_note = v->note;
    AUD_TRACE(e, AUD_TRACE_START, v);
    return true;
}

static void set_identity(aud_voice_t *v, int ch, int note, int vel, uint32_t serial)
{
    v->ch = (uint8_t)ch;
    v->note = (uint8_t)note;
    v->vel = (uint8_t)vel;
    v->serial = serial;
    v->sustained = v->sostenuto = 0;
    v->from_tl = v->song = v->end_armed = v->echo = 0;
    v->note_set = 0;
    v->bend_note = 0;
    v->pressure = 0;
}

// Who gives up a voice when none is free. Best victim first:
//   0 a voice already fading out
//   1 an echo repeat that is releasing (quietest), 2 any echo repeat (oldest)
//   3 this channel's releasing voice (quietest), 4 this channel's oldest
//   5, 6 the same on other channels that hold more than their reserve
//   7 anything else (the reserves don't add up: the oldest)
// Stealing inside the channel first keeps one channel's burst from punching
// a hole in another's held notes.
static aud_voice_t *pick_victim(aud_engine_t *e, int ch)
{
    uint8_t cnt[AUD_CHANNELS] = {0};
    for (int i = 0; i < AUD_VOICES; i++) {
        const aud_voice_t *w = &e->voices[i];
        if (w->env != ENV_OFF || w->pend) {
            cnt[w->ch & 15]++;
        }
    }
    aud_voice_t *best = NULL;
    int brank = 99;
    for (int i = 0; i < AUD_VOICES; i++) {
        aud_voice_t *w = &e->voices[i];
        if (w->pend) {
            continue;
        }
        bool rel = w->env == ENV_RELEASE;
        int rank;
        if (w->env == ENV_KILL) {
            rank = 0;
        } else if (w->echo) {
            rank = rel ? 1 : 2;
        } else if (w->ch == ch) {
            rank = rel ? 3 : 4;
        } else if (cnt[w->ch & 15] > w->patch.reserve) {
            rank = rel ? 5 : 6;
        } else {
            rank = 7;
        }
        bool better = rank < brank;
        if (rank == brank) {
            better = (rank == 1 || rank == 3 || rank == 5) ? w->level < best->level
                                                             : (int32_t)(w->order - best->order) < 0;
        }
        if (better) {
            best = w;
            brank = rank;
        }
    }
    return best ? best : &e->voices[0];
}

uint32_t aud_note_start(aud_engine_t *e, int ch, int note, int vel, uint32_t serial, aud_voice_t **out)
{
    aud_chan_t *c = &e->chans[ch];
    if (out) {
        *out = NULL;
    }
    if (!c->handle && c->cfg_slot == AUD_NONE16) {
        return 0;                           // unassigned channels are silent (FR-19)
    }
    bool mpe = e->mpe_first <= e->mpe_last && ch >= e->mpe_first && ch <= e->mpe_last;
    // The patch's voice mode: voices = 1 is mono (legato if it asks), more is a cap.
    uint16_t hm = aud_chan_instr(e, c);
    const aud_patch_t *pp = (hm & H_PATCH) ? &e->cold->patches[hm & 0xFF] : NULL;
    int cap = pp ? pp->voices : 0;
    bool legato = c->legato || (cap == 1 && pp->legato);
    aud_voice_t *v = NULL;
    // Mono (CC 126 or the patch), legato (CC 68 or the patch) and MPE
    // channels keep one sounding voice.
    if (c->mono || legato || mpe || cap == 1) {
        for (int i = 0; i < AUD_VOICES; i++) {
            aud_voice_t *w = &e->voices[i];
            if (w->ch == ch && w->env >= ENV_ATTACK && w->env <= ENV_SUSTAIN && !w->pend) {
                v = w;
                break;
            }
        }
        if (v && legato && !v->is_sample) {
            // Legato: new pitch, same envelope.
            int32_t from = v->note;
            aud_voice_clear_ramps(e, v);
            set_identity(v, ch, note, vel, serial);
            if (c->porta_on && aud_eff(e, v, AUD_P_PORTA) > 0) {
                v->glide = (from - note) * 256;
                uint32_t ns = aud_ms_samples(e->rate, (uint32_t)aud_eff(e, v, AUD_P_PORTA));
                int32_t g = v->glide < 0 ? -v->glide : v->glide;
                v->glide_step = (int32_t)(((int64_t)g << 8) / (ns ? ns : 1)) + 1;
            }
            c->last_note = (uint8_t)note;
            if (out) {
                *out = v;
            }
            return serial;
        }
    }
    // Re-triggering the same note reuses its voice.
    if (!v) {
        for (int i = 0; i < AUD_VOICES; i++) {
            aud_voice_t *w = &e->voices[i];
            if (w->ch == ch && w->note == note && w->env != ENV_OFF && w->env != ENV_KILL && !w->pend) {
                v = w;
                break;
            }
        }
    }
    if (v) {
        aud_voice_clear_ramps(e, v);
        int32_t level = v->level;
        set_identity(v, ch, note, vel, serial);
        if (!voice_begin(e, v)) {
            aud_voice_release(e, v);
            return 0;
        }
        v->level = level;                   // attack from where it is
    } else {
        for (int i = 0; i < AUD_VOICES; i++) {
            if (e->voices[i].env == ENV_OFF && !e->voices[i].pend) {
                v = &e->voices[i];
                break;
            }
        }
        // The patch's cap: at the limit, this channel's oldest note makes room.
        bool steal = !v;
        if (cap > 1) {
            int n = 0;
            aud_voice_t *old = NULL, *queued = NULL;
            for (int i = 0; i < AUD_VOICES; i++) {
                aud_voice_t *w = &e->voices[i];
                if (w->ch != ch || (!w->pend && (w->env == ENV_OFF || w->env == ENV_KILL))) {
                    continue;
                }
                n++;                        // a pending start counts: it is this channel's next note
                if (w->pend) {
                    queued = queued ? queued : w;
                } else if (!old || (int32_t)(w->order - old->order) < 0) {
                    old = w;
                }
            }
            if (n >= cap && (old || queued)) {
                v = old ? old : queued;     // all of them are waiting to start: the new note replaces one
                steal = true;
            }
        }
        if (steal) {
            if (!v) {
                v = pick_victim(e, ch);
                atomic_fetch_add(&e->c_stolen, 1);
            }
            // Fade the old note for 2 ms, then start this one (no click).
            aud_voice_clear_ramps(e, v);
            if (v->env != ENV_KILL) {
                aud_voice_kill(e, v);
            }
            set_identity(v, ch, note, vel, serial);
            v->pend = 1;
            if (out) {
                *out = v;
            }
            return serial;
        }
        aud_voice_clear_ramps(e, v);
        set_identity(v, ch, note, vel, serial);
        v->level = 0;
        v->gl = v->gr = 0;
        if (!voice_begin(e, v)) {
            v->env = ENV_OFF;
            v->serial = 0;
            return 0;
        }
    }
    if (out) {
        *out = v;
    }
    return serial;
}

void aud_voice_release(aud_engine_t *e, aud_voice_t *v)
{
    if (v->env == ENV_OFF || v->env == ENV_RELEASE || v->env == ENV_KILL) {
        return;
    }
    v->env = ENV_RELEASE;
    v->rate = env_rate(e, aud_eff(e, v, AUD_P_RELEASE), AUD_MIN_RELEASE_MS);
    v->sustained = v->sostenuto = 0;
    v->end_armed = 0;
    AUD_TRACE(e, AUD_TRACE_RELEASE, v);
}

void aud_voice_kill(aud_engine_t *e, aud_voice_t *v)
{
    if (v->env == ENV_OFF) {
        return;
    }
    AUD_TRACE(e, AUD_TRACE_RELEASE, v);
    v->env = ENV_KILL;
    v->rate = env_rate(e, AUD_KILL_MS, AUD_KILL_MS);
    v->sustained = v->sostenuto = 0;
    v->end_armed = 0;
}

// Note-off for one voice, through the pedals.
void aud_voice_off(aud_engine_t *e, aud_voice_t *v)
{
    aud_chan_t *c = &e->chans[v->ch];
    if (v->env < ENV_ATTACK || v->env > ENV_SUSTAIN) {
        return;
    }
    if (c->sustain || v->sostenuto) {
        v->sustained = 1;
        v->end_armed = 0;
        return;
    }
    aud_voice_release(e, v);
}

void aud_note_stop(aud_engine_t *e, int ch, int note)
{
    for (int i = 0; i < AUD_VOICES; i++) {
        aud_voice_t *v = &e->voices[i];
        if (v->ch == ch && v->note == note) {
            if (v->pend) {
                v->pend = 0;                // never started: drop it with the fade
                v->serial = 0;
                continue;
            }
            aud_voice_off(e, v);
        }
    }
}

// ---------------------------------------------------------------------------
// Rendering

// The noise source behind AUD_WAVE_NOISE. White, pink and brown share the
// clocked LFSR (so the note still sets how bright they are); pink and brown
// filter it. Metallic and digital are pitched: they follow the note.
static const uint32_t s_metal_ratio[6] = { 65536, 97172, 117984, 166856, 172380, 255380 };   // TR-808 cymbal, Q16

static inline int16_t clamp16(int32_t x)
{
    return (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
}

static void noise(aud_voice_t *v, int16_t *t, int n, uint32_t step)
{
    uint32_t lf = v->noise, np = v->noise_ph;
    int32_t *z = v->nz;
    switch (v->noise_type) {
    case AUD_NOISE_METALLIC:
        for (int i = 0; i < n; i++) {
            int32_t sum = 0;
            for (int k = 0; k < 6; k++) {
                uint32_t p = (uint32_t)z[k] + (uint32_t)(((uint64_t)step * s_metal_ratio[k]) >> 16);
                z[k] = (int32_t)p;
                sum += (p & 0x80000000u) ? -1 : 1;
            }
            t[i] = (int16_t)(sum * 5461);
        }
        break;
    case AUD_NOISE_DIGITAL: {           // 15-bit LFSR in short mode: a 93-step loop, one loop per note period
        uint64_t inc = (uint64_t)step * 93u;
        for (int i = 0; i < n; i++) {
            uint64_t a = (uint64_t)np + inc;
            uint32_t clocks = (uint32_t)(a >> 32);
            np = (uint32_t)a;
            if (clocks > 93) {
                clocks = 93;
            }
            while (clocks--) {
                uint32_t fb = (lf ^ (lf >> 6)) & 1u;
                lf = (lf >> 1) | (fb << 14);
            }
            t[i] = (lf & 1u) ? -24576 : 24576;
        }
        break;
    }
    default: {                          // white: a 16-bit LFSR clocked at 16x the note frequency
        // Pink and brown filter an xorshift source clocked the same way:
        // successive LFSR words share 15 bits, which would tilt them before
        // the filter does.
        uint32_t ns = step << 4, x = (uint32_t)z[5] ? (uint32_t)z[5] : 0x9E3779B9u ^ v->note;
        for (int i = 0; i < n; i++) {
            uint32_t old = np;
            np += ns;
            bool tick = np < old || ns >= 0x80000000u;
            if (tick) {
                lf = (lf >> 1) ^ (-(lf & 1u) & 0xB400u);
            }
            int32_t w = (int16_t)lf;
            if (v->noise_type != AUD_NOISE_WHITE) {
                if (tick) {
                    x ^= x << 13;
                    x ^= x >> 17;
                    x ^= x << 5;
                }
                w = (int16_t)(x >> 16);
            }
            if (v->noise_type == AUD_NOISE_PINK) {          // Paul Kellet's economy filter, -3 dB/octave
                z[0] = (int32_t)(((int64_t)z[0] * 32691 + (int64_t)w * 3246) >> 15);
                z[1] = (int32_t)(((int64_t)z[1] * 31556 + (int64_t)w * 9716) >> 15);
                z[2] = (int32_t)(((int64_t)z[2] * 18678 + (int64_t)w * 34495) >> 15);
                w = clamp16((z[0] + z[1] + z[2] + ((w * 6056) >> 15)) >> 3);
            } else if (v->noise_type == AUD_NOISE_BROWN) {  // leaky integrator, -6 dB/octave
                z[3] += w >> 5;
                z[3] -= z[3] >> 9;
                w = clamp16(z[3]);
            }
            t[i] = (int16_t)w;
        }
        z[5] = (int32_t)x;
        break;
    }
    }
    v->noise = lf;
    v->noise_ph = np;
}

// Pulse width on every wave but noise. The square's duty is the threshold itself; for sine, saw and
// triangle the phase is warped so the first `pw` of the cycle plays the wave's first half and the rest
// its second half (the Casio CZ "phase distortion" trick): pw 0.5 is the plain wave, away from it the
// wave leans to one side, as a pulse does. pm.pw is the threshold (32-bit phase); k1 and k2 are the two
// slopes, 0.5 / pw and 0.5 / (1 - pw) in Q16. pm.flat (pw 0.5) skips the warp, so the default is unchanged.
typedef struct {
    uint32_t pw, k1, k2;
    bool flat;
} pwm_t;

static void pwm_init(pwm_t *pm, uint32_t pw)
{
    pm->pw = pw;
    pm->flat = pw == 0x80000000u;
    pm->k1 = pm->k2 = 0;
    if (!pm->flat && pw > 0) {
        pm->k1 = (uint32_t)((1ull << 47) / pw);
        pm->k2 = (uint32_t)((1ull << 47) / (0x100000000ull - pw));
    }
}

static inline uint32_t pwm_warp(uint32_t ph, const pwm_t *pm)
{
    if (pm->flat) {
        return ph;
    }
    if (ph < pm->pw) {
        return (uint32_t)(((uint64_t)ph * pm->k1) >> 16);
    }
    return 0x80000000u + (uint32_t)(((uint64_t)(ph - pm->pw) * pm->k2) >> 16);
}

static inline int16_t w_sine(uint32_t ph, const pwm_t *pm)
{
    return (int16_t)sine_at(pwm_warp(ph, pm));
}

static inline int16_t w_pulse(uint32_t ph, const pwm_t *pm)
{
    return ph < pm->pw ? 32767 : -32767;
}

static inline int16_t w_saw(uint32_t ph, const pwm_t *pm)
{
    return (int16_t)(pwm_warp(ph, pm) >> 16);
}

static inline int16_t w_tri(uint32_t ph, const pwm_t *pm)
{
    int32_t u = (int32_t)(pwm_warp(ph, pm) >> 16);
    return (int16_t)(u < 32768 ? 2 * u - 32768 : 98303 - 2 * u);
}

static inline uint32_t mod_step(uint32_t inc, uint32_t ratio)
{
    uint64_t m = ((uint64_t)inc * ratio) >> 16;
    return m > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)m;
}

// One oscillator loop per waveform and case, so the common one (no FM, a fixed
// step) has nothing extra in it. sa: a step per sample (vibrato) or NULL. fmd:
// the FM depth, Q16: 0 never touches the modulator. With FM a sine at fmr
// (Q16) times the carrier's own step shifts the carrier's phase by up to
// +-1 cycle at depth 1; its phase is its own, so ratios like 1.05 stay
// non-integer.
#define OSC_LOOPS(W)                                                                    \
    if (fmd) {                                                                          \
        uint32_t mp = v->fm_phase;                                                      \
        for (int i = 0; i < n; i++) {                                                   \
            uint32_t inc = sa ? sa[i] : step;                                           \
            uint32_t dev = (uint32_t)((int64_t)sine_at(mp) * fmd) << 1;                 \
            t[i] = W(ph + dev, &pm);                                                     \
            ph += inc;                                                                  \
            mp += mod_step(inc, fmr);                                                   \
        }                                                                               \
        v->fm_phase = mp;                                                               \
    } else if (sa) {                                                                    \
        for (int i = 0; i < n; i++) {                                                   \
            t[i] = W(ph, &pm);                                                           \
            ph += sa[i];                                                                \
        }                                                                               \
    } else {                                                                            \
        for (int i = 0; i < n; i++, ph += step) {                                       \
            t[i] = W(ph, &pm);                                                           \
        }                                                                               \
    }

static void osc(aud_voice_t *v, int16_t *t, int n, uint32_t step, uint32_t pw, const uint32_t *sa,
                uint32_t fmd, uint32_t fmr)
{
    uint32_t ph = v->phase;
    pwm_t pm;
    pwm_init(&pm, pw);
    switch (v->wave) {
    case AUD_WAVE_SINE: OSC_LOOPS(w_sine) break;
    case AUD_WAVE_PULSE: OSC_LOOPS(w_pulse) break;
    case AUD_WAVE_SAW: OSC_LOOPS(w_saw) break;
    case AUD_WAVE_TRI: OSC_LOOPS(w_tri) break;
    default:
        noise(v, t, n, step);
        ph += step * (uint32_t)n;
        break;
    }
    v->phase = ph;
}

// ---------------------------------------------------------------------------
// Pitch loudness
//
// A bare synth plays every note at the same amplitude, but the ear does not hear it so: by the ISO 226:2003
// equal-loudness contours (60 phon, relative to 1 kHz) a 63 Hz tone needs about 26 dB more level than 1 kHz
// to sound as loud, 32 Hz about 39 dB; the ear is most sensitive at 2.5 to 4 kHz (about 3 dB more than at
// 1 kHz). Small earbuds add their own bass roll-off below 100 to 200 Hz. So low notes vanish and high ones
// pierce. Keyboards and tracker players fix that with a keyboard-follow level curve; this is that curve.
//
// The curve is in dB against MIDI note, 0 dB at AUD_PGAIN_REF (C5, 523 Hz, the middle of what the badge
// plays), linear in dB between the points and flat beyond the ends. It follows roughly half of the equal-
// loudness difference (full compensation would need +26 dB at 63 Hz: no headroom and speaker excursion),
// with the boost capped at AUD_PGAIN_MAX_DB. The cap is chosen so a lone voice stays below full scale:
// AUD_VOICE_SCALE 0.35 * 10^(9/20) = 0.99. The highs lose up to 10 dB: above the 1 kHz octave the ear and the
// small drivers get steadily harsher, and a note's top harmonics are in the most sensitive range.
// Tune by editing the table; each entry is {MIDI note, dB * 10}.
#define AUD_PGAIN_MAX_DB10  90          // the cap on the boost: +9 dB
static const struct { int16_t note, db10; } s_pgain[] = {
    { 0, AUD_PGAIN_MAX_DB10 },
    { 24, AUD_PGAIN_MAX_DB10 },         // 32.7 Hz
    { 36, AUD_PGAIN_MAX_DB10 },         // C2, 65 Hz
    { 48, 70 },                         // 131 Hz
    { 60, 30 },                         // C4, 262 Hz
    { 72, 0 },                          // C5, 523 Hz: the reference
    { 84, -15 },                        // 1047 Hz
    { 96, -40 },                        // 2093 Hz
    { 108, -70 },                       // 4186 Hz
    { 120, -90 },                       // 8372 Hz
    { 127, -100 },                      // 12.5 kHz
};

// Bass harmonics. A sine or triangle below AUD_BASS_HARM_TOP is too low for small headphones to reproduce:
// its 2nd and 3rd harmonics are added (and the sum normalised), so the pitch is still heard through the
// harmonics ("missing fundamental") when the fundamental itself is not. The weight of each harmonic grows
// linearly from 0 at AUD_BASS_HARM_TOP to AUD_BASS_HARM_MAX at AUD_BASS_HARM_FULL. Pulse and saw already
// carry harmonics; samples and noise are left alone.
#define AUD_BASS_HARM_TOP   36          // MIDI note: C2, 65 Hz
#define AUD_BASS_HARM_FULL  12          // C0.., 16 Hz
#define AUD_BASS_HARM_MAX   (AUD_ONE * 6 / 10)

uint32_t aud_pitch_gain_q16(int32_t pitch)
{
    int32_t n = pitch >> 8, f = pitch & 255;     // note, 1/256
    int32_t db10x256 = s_pgain[0].db10 * 256;
    const int cnt = (int)(sizeof(s_pgain) / sizeof(s_pgain[0]));
    if (pitch >= s_pgain[cnt - 1].note * 256) {
        db10x256 = s_pgain[cnt - 1].db10 * 256;
    } else if (pitch > 0) {
        for (int i = 1; i < cnt; i++) {
            if (n < s_pgain[i].note) {
                int32_t span = (s_pgain[i].note - s_pgain[i - 1].note) * 256;
                int32_t at = (n - s_pgain[i - 1].note) * 256 + f;
                db10x256 = s_pgain[i - 1].db10 * 256 +
                           (int32_t)(((int64_t)(s_pgain[i].db10 - s_pgain[i - 1].db10) * 256 * at) / span);
                break;
            }
        }
    }
    // dB -> octaves of amplitude (/ 6.0206) -> 1/256 semitone (* 3072): 510.25 per dB
    return aud_pitch_ratio_q16((int32_t)(((int64_t)db10x256 * 5103) / 25600));
}

uint32_t aud_bass_harm_q16(int32_t pitch)
{
    int32_t top = AUD_BASS_HARM_TOP * 256, full = AUD_BASS_HARM_FULL * 256;
    if (pitch >= top) {
        return 0;
    }
    if (pitch <= full) {
        return AUD_BASS_HARM_MAX;
    }
    return (uint32_t)(((int64_t)(top - pitch) * AUD_BASS_HARM_MAX) / (top - full));
}

// y = (x + h * T2(x) + h * T3(x)) / (1 + 2h) on a sine x: 2nd harmonic cos 2t = 1 - 2x^2 (no DC), 3rd
// harmonic sin 3t = 3x - 4x^3. For a triangle it is the same shaper, applied to the triangle.
static void bass_harmonics(int16_t *t, int n, uint32_t h)
{
    int32_t norm = (int32_t)(((int64_t)AUD_ONE * AUD_ONE) / (AUD_ONE + 2 * (int64_t)h));   // Q16
    for (int i = 0; i < n; i++) {
        int32_t x = t[i];                                            // Q15
        int32_t x2 = (x * x) >> 15;                                  // Q15
        int32_t x3 = (x2 * x) >> 15;
        int32_t t2 = 32768 - 2 * x2;
        int32_t t3 = 3 * x - 4 * x3;
        int64_t y = (int64_t)x * AUD_ONE + (int64_t)h * (t2 + t3);
        t[i] = (int16_t)aud_clampi((int32_t)((y * norm) >> 32), -32767, 32767);
    }
}

// Returns false when a one-shot ran out (the voice ends).
static bool sampler(aud_voice_t *v, int16_t *t, int n, uint32_t step, bool loop)
{
    const aud_sample_t *s = v->smp;
    uint32_t idx = v->phase, fr = v->frac;
    uint32_t end = loop ? s->loop_end : s->len;
    uint32_t span = s->loop_end - s->loop_start;
    for (int i = 0; i < n; i++) {
        if (idx >= end) {
            if (!loop) {
                memset(t + i, 0, (size_t)(n - i) * sizeof(int16_t));
                v->phase = idx;
                return false;
            }
            while (idx >= end) {
                idx -= span;
            }
        }
        int32_t a = s->data[idx];
        uint32_t j = idx + 1;
        int32_t b = j < end ? s->data[j] : loop ? s->data[s->loop_start] : 0;
        t[i] = (int16_t)(a + (((b - a) * (int32_t)fr) >> 16));
        fr += step;
        idx += fr >> 16;
        fr &= 0xFFFF;
    }
    v->phase = idx;
    v->frac = fr;
    return true;
}

static uint32_t synth_step(const aud_engine_t *e, int32_t pitch)
{
    uint64_t f = ((uint64_t)AUD_F0_Q16 * aud_pitch_ratio_q16(pitch)) >> 16;     // Hz, Q16
    uint64_t st = (f << 16) / e->rate;
    return st > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)st;
}

// 2^(semis * ln2 / 12) for small signed semis (Q16 in, Q16 out): the
// series to the cube is within 0.4% up to 12 semitones and 0.002% at 2.6.
static inline uint32_t vib_ratio(int32_t semis_q16)
{
    int64_t y = ((int64_t)semis_q16 * 3785) >> 16;          // Q16 of semis * ln2 / 12
    int64_t y2 = (y * y) >> 16;
    int64_t r = AUD_ONE + y + (y2 >> 1) + (((y2 * y) >> 16) / 6);
    return r < 0 ? 0 : (uint32_t)r;
}

static inline uint32_t phase_from_degrees(int32_t deg_q16)
{
    return (uint32_t)(((uint64_t)(uint32_t)deg_q16 << 32) / ((uint64_t)360 << 16));
}

void aud_voice_render(aud_engine_t *e, aud_voice_t *v, int n)
{
    aud_chan_t *c = &e->chans[v->ch];
    int16_t *t = e->tmp;
    int32_t *L = e->acc_l + e->render_pos, *R = e->acc_r + e->render_pos;
    int32_t gl0 = v->gl, gr0 = v->gr, gl1, gr1;
    bool alive = true;

    if (v->env == ENV_KILL) {
        env_advance(e, v, n);
        int32_t lv = v->level >> 8;
        gl1 = aud_mul16(v->kgl, lv);
        gr1 = aud_mul16(v->kgr, lv);
        if (v->is_sample) {
            alive = sampler(v, t, n, v->step, v->smp->loop_end > v->smp->loop_start);
        } else {
            osc(v, t, n, v->step, (uint32_t)aud_eff(e, v, AUD_P_PW) << 16, NULL, v->fm_dev, v->fm_ratio);
            if (v->harm) {
                bass_harmonics(t, n, v->harm);
            }
        }
    } else {
        ramps_advance(e, v, n);
        if (v->age == 0) {
            v->lfo_phase = phase_from_degrees(aud_eff(e, v, AUD_P_LFO_PHASE));  // the LFO starts at its phase
        }
        // LFO: pitch and amplitude follow it sample by sample, cutoff once a segment
        int32_t rate = aud_eff(e, v, AUD_P_VIB_RATE);
        uint32_t lstep = (uint32_t)(((uint64_t)(uint32_t)rate << 16) / e->rate);
        int32_t fade = AUD_ONE;
        int32_t delay = aud_eff(e, v, AUD_P_VIB_DELAY);
        if (delay > 0) {
            uint32_t ds = aud_ms_samples(e->rate, (uint32_t)delay);
            fade = v->age >= ds ? AUD_ONE : (int32_t)(((uint64_t)v->age << 16) / (ds ? ds : 1));
        }
        uint8_t tg = v->patch.lfo_targets;
        int32_t vdepth = (tg & AUD_LFO_PITCH) ? aud_mul16(aud_eff(e, v, AUD_P_VIB_DEPTH), fade) : 0;  // semitones Q16
        int32_t trem = (tg & AUD_LFO_AMP) ? aud_mul16(aud_eff(e, v, AUD_P_TREM), fade) : 0;
        bool vib_ps = vdepth > 0 && !v->is_sample;
        int16_t *lb = e->lfo_buf;
        uint32_t ph0 = v->lfo_phase;
        if (vib_ps || trem > 0) {
            for (int i = 0; i < n; i++) {
                lb[i] = (int16_t)sine_at(ph0 + lstep * (uint32_t)i);
            }
        }
        v->lfo_phase = ph0 + lstep * (uint32_t)n;
        int32_t lfo = sine_at(v->lfo_phase);                    // Q15, at the segment's end
        // Pitch, in 1/256 semitone
        int32_t pitch = v->note * 256 + v->bend_note + c->tune_coarse + c->tune_fine + v->glide;
        pitch += (int32_t)(((int64_t)c->bend * c->bend_range) / 8192);
        if (e->mpe_first <= e->mpe_last && v->ch >= e->mpe_first && v->ch <= e->mpe_last && e->mpe_first > 0) {
            const aud_chan_t *mc = &e->chans[e->mpe_first - 1];         // the zone's master channel
            pitch += (int32_t)(((int64_t)mc->bend * mc->bend_range) / 8192);
        }
        pitch += (int32_t)(((int64_t)aud_eff(e, v, AUD_P_DETUNE) * 256 / 100) >> 16);
        if (vdepth > 0 && v->is_sample) {
            pitch += (int32_t)(((int64_t)vdepth * lfo) >> 23);                  // * 256 / 32768 / 65536
        }
        if (v->glide) {
            int32_t d = (int32_t)(((int64_t)v->glide_step * n) >> 8);
            if (!d) {
                d = 1;
            }
            v->glide = v->glide > 0 ? (v->glide > d ? v->glide - d : 0) : (-v->glide > d ? v->glide + d : 0);
        }
        uint32_t step;
        bool loop = false;
        if (v->is_sample) {
            const aud_sample_t *s = v->smp;
            int32_t p = pitch - s->root * 256 + s->fine * 256 / 100 +
                        (int32_t)(((int64_t)c->sample_fine * 256 / 100) >> 16);
            uint64_t st = ((uint64_t)aud_pitch_ratio_q16(p) * s->rate) / e->rate;
            step = st > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)st;
            loop = s->loop_end > s->loop_start && c->loop_override != 0;
        } else {
            step = synth_step(e, pitch);
        }
        v->step = step;
        uint32_t *sa = NULL;
        if (vib_ps) {
            sa = e->step_buf;
            for (int i = 0; i < n; i++) {
                uint64_t st = ((uint64_t)step * vib_ratio((int32_t)(((int64_t)vdepth * lb[i]) >> 15))) >> 16;
                sa[i] = st > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)st;
            }
        }
        // Envelope
        env_advance(e, v, n);
        int32_t lv = v->level >> 8;                             // Q16
        // Gain: velocity, volume, CC 7, CC 11, channel level and mute
        int32_t g = (int32_t)((uint32_t)v->vel * v->vel * 65536u / 16129u);
        g = aud_mul16(g, aud_eff(e, v, AUD_P_VOLUME));
        g = aud_mul16(g, (int32_t)((uint32_t)c->vol * c->vol * 65536u / 16129u));
        g = aud_mul16(g, (int32_t)((uint32_t)c->expr * c->expr * 65536u / 16129u));
        g = aud_mul16(g, c->gain);
        g = aud_mul16(g, AUD_VOICE_SCALE);
        if (!v->is_sample && !e->pitch_comp_off) {
            g = aud_mul16(g, (int32_t)aud_pitch_gain_q16(pitch));
        }
        if (e->nch == 2) {
            int32_t pan = aud_eff(e, v, AUD_P_PAN);
            int idx = 64 + (int)(((int64_t)pan * 64) >> 16);
            idx = idx < 0 ? 0 : idx > 128 ? 128 : idx;
            v->kgl = (g * aud_pan_l[idx]) >> 15;
            v->kgr = (g * aud_pan_r[idx]) >> 15;
        } else {
            v->kgl = v->kgr = (g * 23170) >> 15;
        }
        gl1 = aud_mul16(v->kgl, lv);
        gr1 = aud_mul16(v->kgr, lv);
        // Oscillator or sample
        if (v->is_sample) {
            alive = sampler(v, t, n, step, loop);
        } else {
            uint32_t fmd = 0, fmr = AUD_ONE;
            if (v->wave != AUD_WAVE_NOISE) {
                fmd = (uint32_t)aud_eff(e, v, AUD_P_FM_DEPTH);
                fmr = (uint32_t)aud_fm_snap(v->patch.fm_mode, aud_eff(e, v, AUD_P_FM_RATIO));
            }
            v->fm_dev = fmd;
            v->fm_ratio = fmr;
            osc(v, t, n, step, (uint32_t)aud_eff(e, v, AUD_P_PW) << 16, sa, fmd, fmr);
            v->harm = e->pitch_comp_off || (v->wave != AUD_WAVE_SINE && v->wave != AUD_WAVE_TRI) ? 0 : aud_bass_harm_q16(pitch);
            if (v->harm) {
                bass_harmonics(t, n, v->harm);
            }
        }
        // Filter: Chamberlin state-variable, fixed point. LP: the low-pass
        // output. Tilt: the low-pass (tilt < 0) or high-pass (tilt > 0)
        // output crossfaded into the dry signal by |tilt|, so 0 is the dry
        // signal itself and the filter is skipped.
        int32_t tilt1 = 0;
        bool run_filter = v->patch.filter == AUD_FILTER_LP;
        if (v->patch.filter == AUD_FILTER_TILT) {
            tilt1 = aud_eff(e, v, AUD_P_TILT);
            run_filter = tilt1 != 0 || v->tilt_prev != 0;
            if (!run_filter) {
                v->lp = v->bp = 0;
            }
        }
        if (run_filter) {
            int32_t cut = aud_eff(e, v, AUD_P_CUTOFF);
            cut += aud_mul16(aud_eff(e, v, AUD_P_FENV), lv);
            cut += (int32_t)(((int64_t)v->patch.key_track * ((int32_t)v->note - 60) * 65536 / 135) >> 16);
            if (tg & AUD_LFO_CUTOFF) {
                cut += (int32_t)(((int64_t)aud_mul16(v->patch.lfo_cutoff, fade) * lfo) >> 15);
            }
            cut = aud_clampi(cut, 0, AUD_ONE);
            uint32_t fst = synth_step(e, (int32_t)(((int64_t)cut * 135 * 256) >> 16));
            if (fst > 0xFFFFFFFFu / 6) {
                fst = 0xFFFFFFFFu / 6;                      // stable up to fs / 6
            }
            int32_t f = 2 * sine_at(fst >> 1);
            if (f > 32000) {
                f = 32000;
            }
            int32_t q = 23170 - aud_mul16(aud_eff(e, v, AUD_P_RES), 21532);  // Q14: 1.41 .. 0.1
            int32_t lp = v->lp, bp = v->bp;
            int32_t tilt0 = v->tilt_prev;
            bool tilt_mode = v->patch.filter == AUD_FILTER_TILT;
            for (int i = 0; i < n; i++) {
                int32_t x = t[i];
                lp += (f * bp) >> 15;
                lp = aud_clampi(lp, -65535, 65535);
                int32_t hp = aud_clampi(x - lp - ((q * bp) >> 14), -65535, 65535);
                bp = aud_clampi(bp + ((f * hp) >> 15), -65535, 65535);
                if (tilt_mode) {
                    int32_t sw = tilt0 + (int32_t)(((int64_t)(tilt1 - tilt0) * (i + 1)) / n);
                    int32_t w = sw < 0 ? -sw : sw;
                    int32_t wet = sw < 0 ? lp : hp;
                    x += (int32_t)(((int64_t)(wet - x) * w) >> 16);
                } else {
                    x = lp;
                }
                t[i] = (int16_t)aud_clampi(x, -32767, 32767);
            }
            v->lp = lp;
            v->bp = bp;
        }
        v->tilt_prev = tilt1;
        // Bit crusher: before the envelope (it is in the gains), so a release
        // tail is the same crushed wave at a falling level, not noise.
        int32_t bits = aud_eff(e, v, AUD_P_BITS);
        if (bits < 16) {
            int sh = bits <= 4 ? 12 : bits <= 8 ? 8 : 4;
            int32_t half = 1 << (sh - 1);
            for (int i = 0; i < n; i++) {
                int32_t x = ((t[i] + half) >> sh) * (1 << sh);
                t[i] = (int16_t)(x > 32767 ? 32767 : x);
            }
        }
        // Damping: a one-pole low-pass (state in Q8), per voice. At 0 it is
        // bypassed bit-exactly and the state follows the signal, so turning it
        // up mid-note starts from the current sample, not from a jump.
        uint32_t damp = (uint32_t)aud_eff(e, v, AUD_P_DAMPING);
        if (damp != v->damp_level) {
            v->damp_level = damp;
            v->damp_a = aud_damping_coef(damp, e->rate);
        }
        if (v->damp_a) {
            int32_t da = v->damp_a, dy = v->damp_y;
            for (int i = 0; i < n; i++) {
                dy += (int32_t)(((int64_t)(t[i] * 256 - dy) * da) >> 16);
                t[i] = (int16_t)(dy >> 8);
            }
            v->damp_y = dy;
        } else if (n > 0) {
            v->damp_y = t[n - 1] * 256;
        }
        // Tremolo, per sample: 0 at the LFO's lowest, `trem` at its highest
        if (trem > 0) {
            for (int i = 0; i < n; i++) {
                int32_t dip = (int32_t)(((int64_t)trem * (lb[i] + 32768)) >> 16);
                t[i] = (int16_t)(((int32_t)t[i] * (AUD_ONE - dip)) >> 16);
            }
        }
    }
    // Mix with gains ramped across the segment
    int32_t dl = (gl1 - gl0) / n, dr = (gr1 - gr0) / n, gl = gl0, gr = gr0;
    if (e->nch == 2) {
        for (int i = 0; i < n; i++) {
            gl += dl;
            gr += dr;
            L[i] += (t[i] * gl) >> 16;
            R[i] += (t[i] * gr) >> 16;
        }
    } else {
        for (int i = 0; i < n; i++) {
            gl += dl;
            L[i] += (t[i] * gl) >> 16;
        }
    }
    v->gl = gl1;
    v->gr = gr1;
    v->age += (uint32_t)n;
    if (!alive) {
        v->env = ENV_OFF;
    }
    if (v->env == ENV_OFF) {
        aud_voice_clear_ramps(e, v);
        v->gl = v->gr = 0;
        if (!v->pend) {
            AUD_TRACE(e, AUD_TRACE_END, v);
        }
        if (v->pend) {
            // A stolen voice's fade is over: start the note that took it.
            v->pend = 0;
            v->level = 0;
            if (!voice_begin(e, v)) {
                v->env = ENV_OFF;
                v->serial = 0;
            }
        } else {
            v->serial = 0;
        }
    }
}

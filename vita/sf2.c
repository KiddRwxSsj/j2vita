/*
 * MIDI through TinySoundFont with the .sf2 the player puts in ux0:data/j2vita.
 * The big banks don't fit in memory, so only the instruments a song plays get
 * read from the card. Songs run on the mixer thread, several at once if needed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>
#include <SDL_mixer.h>
#include <psp2/io/stat.h>
#include "j2vita.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#define TSF_IMPLEMENTATION
#define TSF_STATIC
#define TSF_NO_STDIO
#define TSF_SAMPLES_SHORT
#include "tsf.h"
#define TML_IMPLEMENTATION
#define TML_STATIC
#define TML_NO_STDIO
#include "tml.h"
#pragma GCC diagnostic pop

#define VOICES 48
#define BLOCK 64
#define TAIL_MS 2000
#define CACHE_MAX (48 * 1024 * 1024)

typedef struct Song {
    tsf *f;
    tml_message *msgs, *next;
    double ms, end_ms;
    int loops, playing, volume;
    struct Song *link;
} Song;

typedef struct { unsigned start, count; short *data; } Sample;

void javacall_printf(const char *fmt, ...);

static FILE *font;
static tsf *bank;
static unsigned smpl_pos, smpl_count;
static Sample *cache;
static int cache_len, cache_cap;
static size_t cache_bytes;
static Song *songs;
static SDL_mutex *lock;
static int tried, rate;

int sf2_exists(void) {
    SceIoStat st;
    return sceIoGetstat(J2V_SF2, &st) >= 0;
}

static int f_read(void *fp, void *p, unsigned n) { return fread(p, 1, n, fp) == n; }
static int f_skip(void *fp, unsigned n) { return !fseek(fp, n, SEEK_CUR); }

/* finds the sample data, tsf only skips over it */
static int find_samples(void) {
    unsigned char h[12];
    unsigned pos = 12, size, end;
    while (!fseek(font, pos, SEEK_SET) && fread(h, 1, 12, font) == 12) {
        memcpy(&size, h + 4, 4);
        if (!memcmp(h, "LIST", 4) && !memcmp(h + 8, "sdta", 4)) {
            end = pos + 8 + size;
            for (pos += 12; pos < end; pos += 8 + size + (size & 1)) {
                if (fseek(font, pos, SEEK_SET) || fread(h, 1, 12, font) < 12)
                    return 0;
                memcpy(&size, h + 4, 4);
                if (memcmp(h, "smpl", 4))
                    continue;
                smpl_pos = pos + 8;
                smpl_count = size / 2;
                return memcmp(h + 8, "OggS", 4) != 0; /* sf3 in disguise */
            }
            return 0;
        }
        pos += 8 + size + (size & 1);
    }
    return 0;
}

static int bank_open(void) {
    struct tsf_stream st = {0};
    int ch;
    Uint16 fmt;
    if (tried)
        return bank != NULL;
    tried = 1;
    font = fopen(J2V_SF2, "rb");
    if (!font)
        return 0;
    st.data = font;
    st.read = f_read;
    st.skip = f_skip;
    lock = SDL_CreateMutex();
    if (lock && Mix_QuerySpec(&rate, &fmt, &ch) && find_samples() && !fseek(font, 0, SEEK_SET))
        bank = tsf_load(&st);
    if (!bank) {
        javacall_printf("[audio] " J2V_SF2 " is not usable, playing MIDI without it\n");
        fclose(font);
        font = NULL;
        return 0;
    }
    tsf_set_output(bank, TSF_STEREO_INTERLEAVED, rate, -6.0f);
    return 1;
}

/* 1 if new MIDI should come here */
int sf2_wanted(void) {
    return j2v_cfg.midi == MIDI_SOUNDFONT && bank_open();
}

static const short *sample_get(unsigned start, unsigned count) {
    short *d;
    int i;
    for (i = 0; i < cache_len; i++)
        if (cache[i].start == start && cache[i].count == count)
            return cache[i].data;
    if (!count || start >= smpl_count || count > smpl_count - start)
        return NULL;
    if (cache_len == cache_cap) {
        Sample *n = realloc(cache, (cache_cap + 64) * sizeof(*cache));
        if (!n)
            return NULL;
        cache = n;
        cache_cap += 64;
    }
    /* one more for the interpolation past the end */
    d = malloc((count + 1) * sizeof(short));
    if (!d)
        return NULL;
    if (fseek(font, smpl_pos + start * 2, SEEK_SET) || fread(d, 2, count, font) != count) {
        free(d);
        return NULL;
    }
    d[count] = 0;
    cache[cache_len].start = start;
    cache[cache_len].count = count;
    cache[cache_len++].data = d;
    cache_bytes += count * 2;
    return d;
}

/* only while nothing plays; every start loads what its song needs again */
static void cache_drop(void) {
    int i, j;
    for (i = 0; i < bank->presetNum; i++)
        for (j = 0; j < bank->presets[i].regionNum; j++)
            bank->presets[i].regions[j].data = NULL;
    for (i = 0; i < cache_len; i++)
        free(cache[i].data);
    cache_len = 0;
    cache_bytes = 0;
}

static void channels_init(tsf *f) {
    int i;
    for (i = 0; i < 16; i++)
        tsf_channel_set_presetnumber(f, i, 0, i == 9);
}

static void event(tsf *f, const tml_message *m) {
    switch (m->type) {
    case TML_PROGRAM_CHANGE: tsf_channel_set_presetnumber(f, m->channel, m->program, m->channel == 9); break;
    case TML_CONTROL_CHANGE: tsf_channel_midi_control(f, m->channel, m->control, m->control_value); break;
    case TML_PITCH_BEND: tsf_channel_set_pitchwheel(f, m->channel, m->pitch_bend); break;
    case TML_NOTE_OFF: tsf_channel_note_off(f, m->channel, m->key); break;
    case TML_NOTE_ON:
        if (m->velocity)
            tsf_channel_note_on(f, m->channel, m->key, m->velocity / 127.0f);
        else
            tsf_channel_note_off(f, m->channel, m->key);
        break;
    }
}

/* reads the samples for every note of the song */
static void load_samples(Song *s) {
    const tml_message *m;
    tsf *t = tsf_copy(bank);
    if (!t)
        return;
    channels_init(t);
    for (m = s->msgs; m; m = m->next) {
        struct tsf_preset *p;
        int i;
        if (m->type == TML_PROGRAM_CHANGE || m->type == TML_CONTROL_CHANGE)
            event(t, m);
        if (m->type != TML_NOTE_ON || !m->velocity)
            continue;
        p = &bank->presets[tsf_channel_get_preset_index(t, m->channel)];
        for (i = 0; i < p->regionNum; i++) {
            struct tsf_region *r = &p->regions[i];
            if (!r->data && m->key >= r->lokey && m->key <= r->hikey &&
                m->velocity >= r->lovel && m->velocity <= r->hivel)
                r->data = sample_get(r->dataStart, r->end);
        }
    }
    tsf_close(t);
}

static void rewind_song(Song *s) {
    int i;
    for (i = 0; i < 16; i++) {
        tsf_channel_midi_control(s->f, i, 121, 0);
        tsf_channel_set_sustain(s->f, i, 0);
        tsf_channel_set_pitchwheel(s->f, i, 8192);
    }
    channels_init(s->f);
    s->next = s->msgs;
    s->ms = 0;
}

static void song_render(Song *s, short *out, int frames) {
    short buf[BLOCK * 2];
    while (frames > 0 && s->playing) {
        int i, n = frames < BLOCK ? frames : BLOCK;
        for (; s->next && s->next->time <= s->ms; s->next = s->next->next)
            event(s->f, s->next);
        tsf_render_short(s->f, buf, n, 0);
        for (i = 0; i < n * 2; i++) {
            int v = out[i] + buf[i] * s->volume / 100;
            out[i] = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
        }
        s->ms += n * 1000.0 / rate;
        out += n * 2;
        frames -= n;
        if (s->next)
            continue;
        if (s->loops) {
            if (s->loops > 0)
                s->loops--;
            rewind_song(s);
        } else if (!tsf_active_voice_count(s->f) || s->ms > s->end_ms + TAIL_MS) {
            s->playing = 0;
        }
    }
}

static void SDLCALL render(void *ud, Uint8 *stream, int len) {
    Song *s;
    (void)ud;
    if (menu_is_open())
        return;
    SDL_LockMutex(lock);
    for (s = songs; s; s = s->link)
        song_render(s, (short *)stream, len / 4);
    SDL_UnlockMutex(lock);
}

void *sf2_open(const unsigned char *data, int len) {
    Song *s = calloc(1, sizeof(*s));
    tml_message *m;
    if (!s)
        return NULL;
    s->volume = 100;
    s->msgs = tml_load_memory(data, len);
    s->f = s->msgs ? tsf_copy(bank) : NULL;
    if (!s->f || !tsf_set_max_voices(s->f, VOICES)) {
        tsf_close(s->f);
        tml_free(s->msgs);
        free(s);
        return NULL;
    }
    for (m = s->msgs; m; m = m->next)
        s->end_ms = m->time;
    load_samples(s);
    SDL_LockMutex(lock);
    s->link = songs;
    songs = s;
    SDL_UnlockMutex(lock);
    return s;
}

void sf2_close(void *song) {
    Song **p, *s = song;
    SDL_LockMutex(lock);
    for (p = &songs; *p; p = &(*p)->link)
        if (*p == s) {
            *p = s->link;
            break;
        }
    SDL_UnlockMutex(lock);
    tsf_close(s->f);
    tml_free(s->msgs);
    free(s);
}

/* loops: extra times to play it, -1 forever */
void sf2_play(void *song, int loops) {
    Song *s = song, *i;
    int busy = 0, v;
    SDL_LockMutex(lock);
    s->playing = 0;
    for (i = songs; i; i = i->link)
        busy |= i->playing;
    if (!busy && cache_bytes > CACHE_MAX)
        cache_drop();
    SDL_UnlockMutex(lock);
    load_samples(s);
    SDL_LockMutex(lock);
    /* right away, what they were playing may be gone from the cache */
    for (v = 0; v < s->f->voiceNum; v++)
        s->f->voices[v].playingPreset = -1;
    rewind_song(s);
    s->loops = loops;
    s->playing = 1;
    SDL_UnlockMutex(lock);
    Mix_HookMusic(render, NULL);
}

void sf2_stop(void *song) {
    SDL_LockMutex(lock);
    ((Song *)song)->playing = 0;
    SDL_UnlockMutex(lock);
}

void sf2_rewind(void *song) {
    Song *s = song;
    SDL_LockMutex(lock);
    tsf_note_off_all(s->f);
    rewind_song(s);
    SDL_UnlockMutex(lock);
}

int sf2_playing(void *song) { return ((Song *)song)->playing; }
void sf2_volume(void *song, int percent) { ((Song *)song)->volume = percent; }
double sf2_seconds(void *song) { return ((Song *)song)->end_ms / 1000.0; }

// Minimal self-contained audio mixer replacing the SDL_mixer subset used by
// the host (BGM streaming, voice on channel 0, SE on channels 1..15, a master
// music hook for movie audio).  Backed by SDL3's audio stream API; OGG Vorbis
// is decoded with libvorbisfile, WAV with SDL_LoadWAV_IO.
#pragma once

#include "sdlcompat.h"

#include <cstddef>
#include <cstdint>

struct Mix_Music;
struct Mix_Chunk;

#define MIX_MAX_VOLUME 128

// API mirrors the SDL_mixer calls used by main.cpp / movie.cpp.
bool Mix_OpenAudio(int frequency, SDL_AudioFormat format, int channels, int chunksize);
void Mix_CloseAudio();
const char *Mix_GetError();
int Mix_Init(int flags);
void Mix_Quit();

Mix_Music *Mix_LoadMUS_RW(SDL_IOStream *io, int freesrc);
void Mix_FreeMusic(Mix_Music *music);
int Mix_PlayMusic(Mix_Music *music, int loops);
int Mix_PlayingMusic();
void Mix_HaltMusic();
void Mix_FadeOutMusic(int ms);
int Mix_VolumeMusic(int volume);

Mix_Chunk *Mix_LoadWAV_RW(SDL_IOStream *io, int freesrc);
void Mix_FreeChunk(Mix_Chunk *chunk);
int Mix_PlayChannel(int channel, Mix_Chunk *chunk, int loops);
int Mix_HaltChannel(int channel);
int Mix_Volume(int channel, int volume);
int Mix_AllocateChannels(int numchans);

bool Mix_QuerySpec(int *frequency, SDL_AudioFormat *format, int *channels);
void Mix_HookMusic(void (*mix_func)(void *udata, unsigned char *stream, int len), void *arg);

#define MIX_INIT_OGG 0x00000008
#define MIX_DEFAULT_FORMAT SDL_AUDIO_S16LE

/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// snd_voip.c -- voice over ip (mm3)
// Original code taken from ezquake 2.2, which used speex
// Now using SDL audio capture (requires SDL 2.0.5 or above)

#include <SDL3/SDL.h>
#include "quakedef.h"
#include "qsound.h"
#include "movie.h"
#include "utils.h"

#ifdef FTE_PEXT2_VOICECHAT

#include <rnnoise.h>
#include <speex/speex.h>
#include <speex/speex_preprocess.h>
#include <opus.h>
#include "snd_voip_jitter.h"

// Codec ids as FTE numbers them, in bits 4-6 of the generation byte
#define VOIP_SPEEX_OLD 0
#define VOIP_OPUS 2
#define VOIP_NO_CODEC 0xff // not a codec: the sender's decoder starts over on its next packet

#define VOIP_OPUS_RATE 48000
#define VOIP_OPUS_FRAME 960 // 20 ms, what we send
#define VOIP_OPUS_SEQ_STEP (VOIP_OPUS_RATE / 400) // FTE counts the sequence in 2.5 ms steps
#define VOIP_OPUS_MIN_BITRATE 6000
#define VOIP_OPUS_MAX_BITRATE 64000
#define VOIP_RNNOISE_FRAME 480 // 10 ms, what RNNoise takes
#define VOIP_LEVEL 2000.0f // how loud speech is made, root mean square of the samples, before cl_voip_micamp
#define VOIP_LEVEL_MAX_GAIN 30.0f
#define VOIP_LEVEL_SPEECH 0.85f // how sure RNNoise must be that it is speech
#define VOIP_LEVEL_LOUDER 0.1f // how fast it follows speech that is louder and more quiet, per frame
#define VOIP_LEVEL_QUIETER 0.05f
#define VOIP_LEVEL_STEP 240 // 5 ms; the gain moves in a line over each
#define VOIP_LEVEL_PEAK 26000.0f
#define VOIP_LEVEL_RISE 1.15f // in a step at most
#define VOIP_PREROLL 2 // frames from just before voice activation that are sent first
#define VOIP_FRAMES 16 // the microphone's thread can have at a time; the capture waits for room
#define VOIP_STALE 1.0 // s of capture that is waiting: there was a long stall, and it is too old to send

// FTEQW type and naming compatibility
// it's not really necessary, simple find & replace would do the job too
#ifdef _MSC_VER
#define VARGS __cdecl
#endif
#ifndef VARGS
#define VARGS
#endif

static void S_Voip_Play_Callback (cvar_t *var, char *string, qbool *cancel);
static void S_Voip_Capture (int minbytes);
static qbool S_Voip_StartThread (void);
static void S_Voip_StopThread (void);
void CL_SendClientCommand (qbool reliable, char *format, ...);

static cvar_t s_inputdevice = { "s_inputdevice", "0", CVAR_NOTFROMSERVER };            // SDL device to use as microphone
static cvar_t cl_voip_send = { "cl_voip_send", "0", CVAR_NOTFROMSERVER };                                  // Sends voice-over-ip data to the server whenever it is set.
static cvar_t cl_voip_vad_threshhold = { "cl_voip_vad_threshhold", "15", CVAR_NOTFROMSERVER };             // This is the threshhold for voice-activation-detection when sending voip data.
static cvar_t cl_voip_vad_speech = { "cl_voip_vad_speech", "0.85", CVAR_NOTFROMSERVER };                   // With Opus: how sure it must be that it is speech, 0-1, for voice activation
static cvar_t cl_voip_vad_delay = { "cl_voip_vad_delay", "0.3", CVAR_NOTFROMSERVER };                      // Keeps sending voice data for this many seconds after voice activation would normally stop.
static cvar_t cl_voip_capturingvol = { "cl_voip_capturingvol", "1" };                  // Multiplier applied while capturing, to avoid your audio from being heard by others.
static cvar_t cl_voip_play = { "cl_voip_play", "1", CVAR_NONE, S_Voip_Play_Callback }; // Enables voip playback from other clients connected to server.
static cvar_t cl_voip_micamp = { "cl_voip_micamp", "2" };                              // Amplifies your microphone when using voip.
static cvar_t cl_voip_demorecord = { "cl_voip_demorecord", "1" };                      // Record VOIP in demo.
static cvar_t cl_voip_showmeter = { "cl_voip_showmeter", "1" };                        // Show speech volume above the hud.  0 = hide, 1=when transmitting, 2=even when voice-activation not triggered
static cvar_t cl_voip_showmeter_x = { "cl_voip_showmeter_x", "0" };                    // horizontal coordinate
static cvar_t cl_voip_showmeter_y = { "cl_voip_showmeter_y", "0" };                    // vertical coordinate
static cvar_t cl_voip_codec = { "cl_voip_codec", "1", CVAR_NOTFROMSERVER };            // 0: speex, 1: opus
static cvar_t cl_voip_bitrate = { "cl_voip_bitrate", "32000", CVAR_NOTFROMSERVER };    // Opus bits per second; less leaves out the highest frequencies
static cvar_t cl_voip_test = { "cl_voip_test", "0", CVAR_NOTFROMSERVER };              // Hear your own voice locally
static cvar_t cl_voip_demo_tracked = { "cl_voip_demo_tracked", "0" };                  // MVD/QTV: play team voice only when it was sent to the tracked player

static float voicevolumemod = 1; // voice volume modifier.

// voip_volume: a player's voice louder or quieter, kept while the slot holds that name
static struct {
	char name[MAX_SCOREBOARDNAME];
	float amp;
} voip_volume[MAX_CLIENTS];

float S_VoipVoiceTransmitVolume(void)
{
	return voicevolumemod;
}

// One frame of the capture. The main thread fills in the first part and the microphone's thread the second
typedef struct {
	short pcm[VOIP_OPUS_FRAME];	/*or a shorter one of Speex*/
	float micamp;	/*cl_voip_micamp and cl_voip_bitrate*/
	int bitrate;
	qbool restart;	/*first of a recording: nothing from before it may be heard*/

	float speech;	/*how likely it is that it was speech, 0-1*/
	float level;	/*sum of the squares of the samples*/
	unsigned int bytes;
	unsigned char data[1024];	/*as S_Voip_EncodeOpus or S_Voip_EncodeSpeex wrote it*/
} voip_frame_t;

static struct
{
	qbool inited;
	qbool loaded;

	struct {
		SpeexBits encbits;
		void *encoder;
		unsigned int framesize;
		unsigned int samplerate;
		SpeexBits decbits[MAX_CLIENTS];
		void *decoder[MAX_CLIENTS];
	} speex;

	struct {
		OpusEncoder *encoder;
		int bitrate;	/*bitrate the encoder was last set to*/
		OpusDecoder *decoder[MAX_CLIENTS];	/*created when that player first sends opus*/
		voip_jitter_t *jitter[MAX_CLIENTS];	/*created with it*/
		int userid[MAX_CLIENTS];	/*whose voice is in it*/
		double checked;	/*when the mixer was last supplied*/
		qbool capturing;	/*which clock that was on*/
	} opus;

	unsigned char decseq[MAX_CLIENTS];	/*sender's sequence, to detect+cover minor packetloss*/
	unsigned char decgen[MAX_CLIENTS];	/*last generation. if it changes, we flush the decoder to reset packet loss*/
	unsigned char deccodec[MAX_CLIENTS];	/*codec of the last packet. if it changes, the decoder starts over too*/
	float lastspoke[MAX_CLIENTS];	/*time when they're no longer considered talking. if future, they're talking*/
	unsigned char newestgen[MAX_CLIENTS];	/*newest generation that has come*/
	double newestgen_until[MAX_CLIENTS];	/*time when an earlier one is no longer late, but someone starting over*/

	int enccodec;	/*codec we capture and send with*/
	unsigned int encsamplerate;
	unsigned int encframesize;

	/*the microphone's thread runs while the capture is open, and then only it uses these and the encoders*/
	SpeexPreprocessState *preproc;	/*without RNNoise: denoises and levels the capture, at the codec's rate and frame size*/
	DenoiseState *denoise;	/*RNNoise, for Opus only: it needs 48 kHz*/
	float speechpower;	/*with RNNoise: how loud you speak, mean square of the samples*/
	unsigned int speechframes;	/*that it is the mean of, until it is old enough to follow slowly*/
	float gain;	/*the capture was last amplified with*/

	SDL_Thread *thread;
	SDL_Semaphore *work;	/*signalled for each frame given to the thread, and to stop it*/
	SDL_Semaphore *done;	/*signalled for each frame it has finished*/
	SDL_AtomicInt stop;
	voip_frame_t frames[VOIP_FRAMES];	/*a ring; the counts below are the main thread's*/
	unsigned int given;	/*to the thread so far*/
	unsigned int finished;	/*by it, as far as we know*/
	unsigned int taken;	/*back from it*/
	unsigned int recording;	/*frames given before this one are from an earlier recording and aren't sent*/
	qbool restart;	/*the next one given is the first of a recording*/
	qbool findsspeech;	/*it uses RNNoise*/
	qbool muted;	/*some of what the microphone has may be from when cl_voip_micamp was 0*/

	unsigned char capturebuf[32768]; /*pending data*/
	unsigned int capturepos;/*amount of pending data*/
	unsigned int encsequence;/*the outgoing sequence count*/
	unsigned int generation;/*incremented whenever capture is restarted*/
	qbool wantsend;	/*set if we're capturing data to send*/
	float voiplevel;	/*your own voice level*/
	unsigned int dumps;	/*trigger a new generation thing after a bit*/
	unsigned int keeps;	/*for vad_delay*/

	struct {
		unsigned char data[1024];	/*as S_Voip_EncodeOpus wrote it*/
		unsigned int bytes;
	} preroll[VOIP_PREROLL];	/*the last Opus frames not sent, for when voice activation opens*/
	unsigned int prerolls;
	qbool online;	/*if what is captured can be sent, not just tested*/

	void *driverctx;	/*capture driver context*/
	int inputdevice;	/*s_inputdevice when it was opened*/
} voice;

static qbool S_Voip_InitSpeex (void)
{
	int i;
	const SpeexMode *mode = speex_lib_get_mode (SPEEX_MODEID_NB);

	speex_bits_init (&voice.speex.encbits);
	speex_bits_reset (&voice.speex.encbits);

	voice.speex.encoder = speex_encoder_init (mode);
	if (!voice.speex.encoder) {
		Com_Printf ("voip: couldn't create the Speex encoder\n");
		return false;
	}

	speex_encoder_ctl (voice.speex.encoder, SPEEX_GET_FRAME_SIZE, &voice.speex.framesize);
	voice.speex.samplerate = 11025;
	speex_encoder_ctl (voice.speex.encoder, SPEEX_SET_SAMPLING_RATE, &voice.speex.samplerate);

	for (i = 0; i < MAX_CLIENTS; i++) {
		speex_bits_init (&voice.speex.decbits[i]);
		speex_bits_reset (&voice.speex.decbits[i]);
		voice.speex.decoder[i] = speex_decoder_init (mode);
		if (!voice.speex.decoder[i]) {
			Com_Printf ("voip: couldn't create the Speex decoder\n");
			return false;
		}
	}
	return true;
}

static void S_Voip_ShutdownSpeex (void)
{
	int i;

	if (voice.speex.encoder)
		speex_encoder_destroy (voice.speex.encoder);
	speex_bits_destroy (&voice.speex.encbits);
	for (i = 0; i < MAX_CLIENTS; i++) {
		if (voice.speex.decoder[i])
			speex_decoder_destroy (voice.speex.decoder[i]);
		speex_bits_destroy (&voice.speex.decbits[i]);
	}
}

static qbool S_Voip_InitOpus (void)
{
	voice.opus.encoder = opus_encoder_create (VOIP_OPUS_RATE, 1, OPUS_APPLICATION_VOIP, NULL);
	if (!voice.opus.encoder) {
		Com_Printf ("voip: couldn't create the Opus encoder\n");
		return false;
	}
	// when there is room, a low quality copy of each frame in the packet after it, for when that one is lost
	opus_encoder_ctl (voice.opus.encoder, OPUS_SET_INBAND_FEC (1));
	opus_encoder_ctl (voice.opus.encoder, OPUS_SET_PACKET_LOSS_PERC (10));
	return true;
}

static void S_Voip_ShutdownOpus (void)
{
	int i;

	if (voice.opus.encoder)
		opus_encoder_destroy (voice.opus.encoder);
	for (i = 0; i < MAX_CLIENTS; i++) {
		if (voice.opus.decoder[i])
			opus_decoder_destroy (voice.opus.decoder[i]);
		Q_free (voice.opus.jitter[i]);
	}
}

// Sets up the codecs the first time voice is used; false if they couldn't be
static qbool S_Voip_Init (void)
{
	if (voice.inited)
		return voice.loaded;
	voice.inited = true;

	voice.loaded = S_Voip_InitSpeex () && S_Voip_InitOpus ();
	return voice.loaded;
}

// The codec to send with, as its id on the wire
static int S_Voip_Codec(void)
{
	return cl_voip_codec.integer == 1 ? VOIP_OPUS : VOIP_SPEEX_OLD;
}

// A player's voip_volume, 1 unless set for the name now in that slot
static float S_Voip_PlayerVolume(unsigned int slot)
{
	if (voip_volume[slot].name[0] && !strcmp(voip_volume[slot].name, cl.players[slot].name)) {
		return voip_volume[slot].amp;
	}
	return 1;
}

static void S_Voip_Amplify(short *pcm, unsigned int samples, float amp)
{
	unsigned int i;

	if (amp == 1) {
		return;
	}
	for (i = 0; i < samples; i++) {
		pcm[i] = bound(-32768, pcm[i] * amp, 32767);
	}
}

static void *S_CaptureDriverInit (int sampleRate)
{
	extern SDL_AudioDeviceID S_SDL_AudioDevice(int index, qbool recording);
	SDL_AudioStream *capture_stream = NULL;
	SDL_AudioSpec desired;
	SDL_AudioDeviceID target_device;

	if (SDL_WasInit (SDL_INIT_AUDIO) == 0) {
		if (!SDL_InitSubSystem (SDL_INIT_AUDIO)) {
			Con_Printf ("Couldn't initialize SDL audio: %s\n", SDL_GetError ());
			return NULL;
		}
	}

	memset (&desired, 0, sizeof (desired));
	desired.freq = sampleRate;
	desired.format = SDL_AUDIO_S16LE;
	desired.channels = 1;

	// Device buffer of the same number of sample frames that SDL2 was asked for
	SDL_SetHint (SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "64");

	target_device = S_SDL_AudioDevice (s_inputdevice.integer, true);
	if (target_device == SDL_AUDIO_DEVICE_DEFAULT_RECORDING && s_inputdevice.integer) {
		Com_Printf ("sound: no input device %d, using the default\n", s_inputdevice.integer);
		Cvar_Set (&s_inputdevice, "0");
	}

	capture_stream = SDL_OpenAudioDeviceStream (target_device, &desired, NULL, NULL);
	if (!capture_stream) {
		Com_Printf ("sound: couldn't open SDL audio capture: %s\n", SDL_GetError ());
		if (target_device != SDL_AUDIO_DEVICE_DEFAULT_RECORDING) {
			Com_Printf ("sound: retrying with default audio device\n");
			capture_stream = SDL_OpenAudioDeviceStream (SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &desired, NULL, NULL);
			if (!capture_stream) {
				Com_Printf ("sound: failure again, aborting...\n");
				return NULL;
			}
			Cvar_Set (&s_inputdevice, "0");
		} else {
			return NULL;
		}
	}

	Com_Printf ("Using SDL audio capture driver: %s @ %d Hz\n", SDL_GetCurrentAudioDriver (), desired.freq);
	SDL_ResumeAudioStreamDevice (capture_stream);

	return (void *)capture_stream;
}

static void S_CaptureDriverStart (void *ctx)
{
	SDL_AudioStream *capture_stream = (SDL_AudioStream *)ctx;

	SDL_ResumeAudioStreamDevice (capture_stream);
}

static void S_CaptureDriverStop (void *ctx)
{
	SDL_AudioStream *capture_stream = (SDL_AudioStream *)ctx;

	SDL_PauseAudioStreamDevice (capture_stream);
}

static void S_CaptureDriverShutdown (void *ctx)
{
	SDL_AudioStream *capture_stream = (SDL_AudioStream *)ctx;

	if (capture_stream) {
		SDL_DestroyAudioStream (capture_stream);
	}
}

static unsigned int S_CaptureDriverUpdate (void* driverContext, unsigned char* buffer, int minBytes, int maxBytes)
{
	SDL_AudioStream *capture_stream = (SDL_AudioStream *)driverContext;
	int available = SDL_GetAudioStreamAvailable (capture_stream);

	if (available >= minBytes) {
		int got = SDL_GetAudioStreamData (capture_stream, buffer, maxBytes);
		return got > 0 ? (unsigned int)got : 0;
	}

	return 0;
}

// Closes what S_Voip_OpenCapture opened
static void S_Voip_CloseCapture (void)
{
	if (voice.driverctx) {
		S_CaptureDriverShutdown (voice.driverctx);
		voice.driverctx = NULL;
	}
	S_Voip_StopThread ();
	if (voice.preproc) {
		speex_preprocess_state_destroy (voice.preproc);
		voice.preproc = NULL;
	}
	if (voice.denoise) {
		rnnoise_destroy (voice.denoise);
		voice.denoise = NULL;
	}
}

// Opens the microphone, and what denoises and levels it, at the codec's rate and frame size
static void S_Voip_OpenCapture (void)
{
	int on = 1;

	voice.enccodec = S_Voip_Codec ();
	voice.encsamplerate = voice.enccodec == VOIP_OPUS ? VOIP_OPUS_RATE : voice.speex.samplerate;
	voice.encframesize = voice.enccodec == VOIP_OPUS ? VOIP_OPUS_FRAME : voice.speex.framesize;

	if (voice.enccodec == VOIP_OPUS)
		voice.denoise = rnnoise_create (NULL);
	voice.findsspeech = voice.denoise != NULL;
	if (voice.denoise) {
		voice.speechpower = 0;
		voice.speechframes = 0;
		voice.gain = 1;
	}
	else {
		voice.preproc = speex_preprocess_state_init (voice.encframesize, voice.encsamplerate);
		if (!voice.preproc)
			return;
		speex_preprocess_ctl (voice.preproc, SPEEX_PREPROCESS_SET_DENOISE, &on);
		speex_preprocess_ctl (voice.preproc, SPEEX_PREPROCESS_SET_AGC, &on);
	}

	if (S_Voip_StartThread ())
		voice.driverctx = S_CaptureDriverInit (voice.encsamplerate);
	voice.inputdevice = s_inputdevice.integer;
	if (!voice.driverctx)
		S_Voip_CloseCapture ();
}

// Neither what is waiting nor what the thread has will be sent
static void S_Voip_DropCaptured (void)
{
	do {
		voice.capturepos = 0;
	} while (S_CaptureDriverUpdate (voice.driverctx, voice.capturebuf, 1, sizeof (voice.capturebuf)));
	voice.recording = voice.given;
}

// What the microphone has isn't for those who hear it from now on: S_Voip_Transmit starts to capture anew
void S_Voip_ForgetCaptured (void)
{
	if (!voice.driverctx)
		return;
	S_CaptureDriverStop (voice.driverctx);
	voice.wantsend = false;
	S_Voip_DropCaptured ();
}

// Voice in packets of its own and voice with the game's packets can overtake each other.
// The decoder would start over for what is left of an earlier generation, and again for the newest.
static qbool S_Voip_LateGeneration (unsigned int sender, unsigned char gen)
{
	unsigned char ahead = (gen - voice.newestgen[sender]) & 0x0f;

	if (ahead >= 8 && cls.realtime < voice.newestgen_until[sender])
		return true;
	if (ahead) {
		voice.newestgen[sender] = gen;
		voice.newestgen_until[sender] = cls.realtime + 1;
	}
	return false;
}

typedef struct voip_data_s {
	unsigned int sender;
	unsigned char gen;
	unsigned char seq;
	int bytes;
	unsigned char data[1024];
} voip_data_t;

// Opus voice that has been received but not played isn't wanted any more
static void S_Voip_ClearSlot(unsigned int slot)
{
	if (voice.opus.jitter[slot]) {
		VoipJitter_Clear(voice.opus.jitter[slot]);
		S_RawAudio(slot, NULL, 0, 0, 0, 0);
	}
}

void S_Voip_ClearAll(void)
{
	int i;

	for (i = 0; i < MAX_CLIENTS; i++) {
		S_Voip_ClearSlot(i);
	}
}

// Demo speed and pause don't slow down the sound, capturing a movie does
static double S_Voip_Time(void)
{
	if (voice.opus.capturing != Movie_IsCapturing()) {
		voice.opus.capturing = !voice.opus.capturing;
		voice.opus.checked = 0;
		S_Voip_ClearAll();
	}
	return voice.opus.capturing ? cls.realtime : Sys_DoubleTime();
}

// One Speex message: each frame behind a length byte, seq counts frames, a gap is filled in by the decoder
static void S_Voip_DecodeSpeex(unsigned int sender, unsigned char gen, unsigned char seq,
	unsigned char *data, int bytes, float amp)
{
	unsigned char *start;
	short decodebuf[1024];
	unsigned int decodesamps, len, newseq, drops;

	decodesamps = 0;
	newseq = 0;
	drops = 0;
	start = data;

	if (voice.decgen[sender] != gen || voice.deccodec[sender] != VOIP_SPEEX_OLD) {
		if (voice.deccodec[sender] == VOIP_OPUS)
			S_Voip_ClearSlot (sender);
		speex_bits_reset (&voice.speex.decbits[sender]);
		voice.decgen[sender] = gen;
		voice.deccodec[sender] = VOIP_SPEEX_OLD;
		voice.decseq[sender] = seq;
	}

	while (bytes > 0) {
		if (decodesamps + voice.speex.framesize > sizeof (decodebuf) / sizeof (decodebuf[0])) {
			S_RawAudio (sender, (byte*)decodebuf, voice.speex.samplerate, decodesamps, 1, 2);
			decodesamps = 0;
		}

		if (voice.decseq[sender] != seq) {
			speex_decode_int (voice.speex.decoder[sender], NULL, decodebuf + decodesamps);
			voice.decseq[sender]++;
			drops++;
		}
		else {
			bytes--;
			len = *start++;
			speex_bits_read_from (&voice.speex.decbits[sender], (char *)start, len);
			bytes -= len;
			start += len;
			speex_decode_int (voice.speex.decoder[sender], &voice.speex.decbits[sender], decodebuf + decodesamps);
			newseq++;
		}
		S_Voip_Amplify (decodebuf + decodesamps, voice.speex.framesize, amp);
		decodesamps += voice.speex.framesize;
	}
	voice.decseq[sender] += newseq;

	if (drops)
		Con_DPrintf ("%i dropped audio frames\n", drops);

	if (decodesamps > 0) {
		S_RawAudio (sender, (byte*)decodebuf, voice.speex.samplerate, decodesamps, 1, 2);
	}
}

// One Opus packet, as FTE sends them: seq counts 2.5 ms steps. It waits in the sender's jitter buffer for S_Voip_Update
static void S_Voip_QueueOpus(unsigned int sender, unsigned char gen, unsigned char seq,
	const unsigned char *data, int bytes)
{
	if (!voice.opus.decoder[sender] && !(voice.opus.decoder[sender] = opus_decoder_create(VOIP_OPUS_RATE, 1, NULL))) {
		return;
	}
	if (!voice.opus.jitter[sender]) {
		voice.opus.jitter[sender] = Q_calloc(1, sizeof(*voice.opus.jitter[sender]));
	}

	if (voice.opus.userid[sender] != cl.players[sender].userid) {
		S_Voip_ClearSlot(sender);
		voice.opus.userid[sender] = cl.players[sender].userid;
	}
	if (cls.demoseeking) {
		return;
	}
	if (voice.deccodec[sender] != VOIP_OPUS) {
		voice.deccodec[sender] = VOIP_OPUS;
		VoipJitter_Break(voice.opus.jitter[sender]);
	}
	VoipJitter_Put(voice.opus.jitter[sender], gen, seq, data, bytes, S_Voip_Time());
}

// Called every frame: keeps the mixer supplied with what is due from the jitter buffers
void S_Voip_Update(void)
{
	short pcm[VOIP_JITTER_MAX_SAMPLES];
	double now = S_Voip_Time();
	double least, queue;
	int i, samples;

	if (now - voice.opus.checked < 0.005) {
		return; // at a high frame rate there is no need to lock the mixer every frame
	}
	voice.opus.checked = now;

	if (voice.driverctx && voice.wantsend)
		S_Voip_Capture (voice.encframesize * 2);

	// what the mixer takes at a time, and enough to last until the next frame, should it take longer than this one
	least = max(VOIP_JITTER_QUEUE, S_MixerBlock() + 0.01);
	queue = bound(least, 2 * cls.trueframetime, VOIP_JITTER_QUEUE_MAX);

	for (i = 0; i < MAX_CLIENTS; i++) {
		if (!voice.opus.jitter[i] || !voice.opus.jitter[i]->running) {
			continue;
		}
		if (voice.opus.userid[i] != cl.players[i].userid) {
			S_Voip_ClearSlot(i); // they left
			voice.opus.userid[i] = cl.players[i].userid;
			continue;
		}
		while (S_RawAudioQueued(i) < queue) {
			samples = VoipJitter_Get(voice.opus.jitter[i], voice.opus.decoder[i], pcm, now);
			if (!samples) {
				break;
			}
			S_Voip_Amplify(pcm, samples, S_Voip_PlayerVolume(i));
			S_RawAudio(i, (byte *)pcm, VOIP_OPUS_RATE, samples, 1, 2);
		}
	}
}

// A voice packet from sender played back, whichever codec it is in
static void S_Voip_Decode(unsigned int sender, unsigned char codec, unsigned char gen, unsigned char seq,
	unsigned char *data, int bytes)
{
	if (codec != VOIP_SPEEX_OLD && codec != VOIP_OPUS) {
		Com_DPrintf("skip voip codec %d\n", codec);
		return;
	}

	voice.lastspoke[sender] = cls.realtime + 0.5;
	if (codec == VOIP_OPUS) {
		S_Voip_QueueOpus(sender, gen, seq, data, bytes);
	}
	else {
		S_Voip_DecodeSpeex(sender, gen, seq, data, bytes, S_Voip_PlayerVolume(sender));
	}
}

// Called when data is received from server
void S_Voip_Parse (void)
{
	unsigned int sender;
	int bytes;
	unsigned char data[1024];
	unsigned char seq, gen, codec;

	sender = MSG_ReadByte ();
	gen = MSG_ReadByte ();
	codec = gen >> 4;
	gen &= 0x0f;
	seq = MSG_ReadByte ();
	bytes = MSG_ReadShort ();

	if (bytes > sizeof (data) || !cl_voip_play.integer || !S_Voip_Init ()) {
		Com_DPrintf ("skip data: %d\n", bytes);
		MSG_ReadSkip (bytes);
		return;
	}
	MSG_ReadData (data, bytes);

	sender &= MAX_CLIENTS - 1;

	// Team voice in an MVD carries its receivers; free-fly still hears all of it.
	// The skipped packets aren't losses to conceal later, so the decoder starts over.
	if (cls.mvdplayback && cl_voip_demo_tracked.integer && Cam_TrackNum() != -1 && CL_Demo_NotForTrackedPlayer()) {
		voice.deccodec[sender] = VOIP_NO_CODEC;
		S_Voip_ClearSlot (sender);
		return;
	}

	if (cl_voip_test.integer && sender == cl.playernum) {
		return;	/*heard locally already*/
	}
	if (CL_VoicePackets () && S_Voip_LateGeneration (sender, gen)) {
		return;
	}
	S_Voip_Decode (sender, codec, gen, seq, data, bytes);
}

// Forgets what was captured before. What it still holds of that would be heard when sending starts again.
static void S_Voip_ResetDenoise(void)
{
	DenoiseState *fresh;

	if (voice.denoise && (fresh = rnnoise_create(NULL))) {
		rnnoise_destroy(voice.denoise);
		voice.denoise = fresh;
	}
}

// Removes the noise from one Opus frame of the capture; returns how likely it is that it was speech, 0-1
static float S_Voip_Denoise(short *pcm)
{
	float samples[VOIP_RNNOISE_FRAME];
	float speech = 0, likely;
	int i, j;

	for (i = 0; i < VOIP_OPUS_FRAME; i += VOIP_RNNOISE_FRAME) {
		for (j = 0; j < VOIP_RNNOISE_FRAME; j++) {
			// inaudible; without it digital silence ends in denormals, which are slow
			samples[j] = pcm[i + j] + (j & 1 ? 0.01f : -0.01f);
		}
		likely = rnnoise_process_frame(voice.denoise, samples, samples);
		speech = max(speech, likely);
		for (j = 0; j < VOIP_RNNOISE_FRAME; j++) {
			pcm[i + j] = bound(-32768, samples[j], 32767);
		}
	}
	return speech;
}

// Amplifies one Opus frame of the capture, so that your speech comes out equally loud whatever the microphone.
// Only speech decides the gain it moves towards, so the first word after a pause isn't too loud.
static void S_Voip_Level(short *pcm, qbool speech, float micamp)
{
	float power = 0, want, limit, step, f;
	int i, j, peak;

	if (micamp <= 0) {
		memset(pcm, 0, VOIP_OPUS_FRAME * sizeof(pcm[0]));
		voice.gain = 1;	// it has to have something to rise from
		return;
	}

	if (speech) {
		for (i = 0; i < VOIP_OPUS_FRAME; i++) {
			power += (float)pcm[i] * pcm[i];
		}
		power /= VOIP_OPUS_FRAME;
		voice.speechframes++;
		// the first frames as they are, then about 0.2 s of speech to follow when it gets louder, 0.4 s when more quiet
		voice.speechpower += (power - voice.speechpower) * max(power > voice.speechpower ? VOIP_LEVEL_LOUDER : VOIP_LEVEL_QUIETER, 1.0f / voice.speechframes);
	}
	want = voice.speechpower ? VOIP_LEVEL / sqrt(voice.speechpower) : 1;
	want = bound(0.1f, want, VOIP_LEVEL_MAX_GAIN) * micamp;

	for (i = 0; i < VOIP_OPUS_FRAME; i += VOIP_LEVEL_STEP) {
		peak = 1;
		for (j = i; j < i + VOIP_LEVEL_STEP; j++) {
			peak = max(peak, abs(pcm[j]));
		}
		// for a frame that begins loud there was no time to come down
		voice.gain = min(voice.gain, VOIP_LEVEL_PEAK / peak);
		// the next step too, so that it is down when that begins
		for (; j < min(i + 2 * VOIP_LEVEL_STEP, VOIP_OPUS_FRAME); j++) {
			peak = max(peak, abs(pcm[j]));
		}
		limit = min(want, VOIP_LEVEL_PEAK / peak);
		limit = min(limit, voice.gain * VOIP_LEVEL_RISE);
		step = (limit - voice.gain) / VOIP_LEVEL_STEP;
		for (j = i; j < i + VOIP_LEVEL_STEP; j++) {
			voice.gain += step;
			f = pcm[j] * voice.gain;
			pcm[j] = bound(-VOIP_LEVEL_PEAK, f, VOIP_LEVEL_PEAK);
		}
		voice.gain = limit;
	}
}

// One Speex frame of the capture into out, behind a length byte; returns the bytes used
static unsigned int S_Voip_EncodeSpeex(short *pcm, unsigned char *out, unsigned int outsize)
{
	speex_bits_reset (&voice.speex.encbits);
	speex_encode_int (voice.speex.encoder, pcm, &voice.speex.encbits);
	out[0] = speex_bits_write (&voice.speex.encbits, (char *)out + 1, outsize - 1);
	return 1 + out[0];
}

// One Opus frame of the capture into out, behind a two-byte length (0: it failed); returns the bytes used
static unsigned int S_Voip_EncodeOpus(const short *pcm, unsigned char *out, unsigned int outsize)
{
	int len = opus_encode(voice.opus.encoder, pcm, VOIP_OPUS_FRAME, out + 2, outsize - 2);

	len = max(len, 0);
	out[0] = len & 0xff;
	out[1] = len >> 8;
	return 2 + len;
}

// cl_voip_bitrate given to the Opus encoder when it changed
static void S_Voip_UpdateOpusBitrate(int bitrate)
{
	if (voice.opus.bitrate != bitrate) {
		voice.opus.bitrate = bitrate;
		opus_encoder_ctl(voice.opus.encoder, OPUS_SET_BITRATE(bitrate));
	}
}

// A new recording: the encoders and what removes the noise forget the one before
static void S_Voip_RestartEncoding (void)
{
	short silence[VOIP_OPUS_FRAME] = { 0 };

	speex_bits_reset (&voice.speex.encbits);
	opus_encoder_ctl (voice.opus.encoder, OPUS_RESET_STATE);
	S_Voip_ResetDenoise ();
	if (voice.preproc)	/*holds the end of the last frame*/
		speex_preprocess_run (voice.preproc, silence);
}

static void S_Voip_EncodeFrame (voip_frame_t *frame)
{
	unsigned int i;
	float f;

	if (frame->restart)
		S_Voip_RestartEncoding ();

	frame->speech = 0;
	if (voice.denoise) {
		frame->speech = S_Voip_Denoise (frame->pcm);
		S_Voip_Level (frame->pcm, frame->speech >= VOIP_LEVEL_SPEECH, frame->micamp);
	}
	else {
		speex_preprocess_run (voice.preproc, frame->pcm);
	}

	frame->level = 0;
	for (i = 0; i < voice.encframesize; i++) {
		f = voice.denoise ? frame->pcm[i] : frame->pcm[i] * frame->micamp;
		frame->pcm[i] = bound (-32768, f, 32767);
		f = (float)abs(frame->pcm[i]);
		frame->level += f*f;
	}

	if (voice.enccodec == VOIP_OPUS) {
		S_Voip_UpdateOpusBitrate (frame->bitrate);
		frame->bytes = S_Voip_EncodeOpus (frame->pcm, frame->data, sizeof (frame->data));
	}
	else {
		frame->bytes = S_Voip_EncodeSpeex (frame->pcm, frame->data, sizeof (frame->data));
	}
}

// The microphone's thread: what takes time is done here, one frame after another.
// No cvars, console or network; what it needs to know comes with each frame.
static int SDLCALL S_Voip_Thread (void *unused)
{
	unsigned int next = 0;

	for (;;) {
		SDL_WaitSemaphore (voice.work);
		if (SDL_GetAtomicInt (&voice.stop))
			return 0;
		S_Voip_EncodeFrame (&voice.frames[next++ % VOIP_FRAMES]);
		SDL_SignalSemaphore (voice.done);
	}
}

// Waits for the frame it is at, not for those after it
static void S_Voip_StopThread (void)
{
	if (voice.thread) {
		SDL_SetAtomicInt (&voice.stop, 1);
		SDL_SignalSemaphore (voice.work);
		SDL_WaitThread (voice.thread, NULL);
		voice.thread = NULL;
	}
	SDL_DestroySemaphore (voice.work);
	SDL_DestroySemaphore (voice.done);
	voice.work = voice.done = NULL;
}

static qbool S_Voip_StartThread (void)
{
	voice.given = voice.finished = voice.taken = voice.recording = 0;
	voice.restart = true;
	SDL_SetAtomicInt (&voice.stop, 0);
	voice.work = SDL_CreateSemaphore (0);
	voice.done = SDL_CreateSemaphore (0);
	if (voice.work && voice.done)
		voice.thread = SDL_CreateThread (S_Voip_Thread, "voice capture", NULL);
	if (!voice.thread)
		Com_Printf ("voip: couldn't start the microphone's thread: %s\n", SDL_GetError ());
	return voice.thread != NULL;
}

// The packets S_Voip_Transmit kept, a message each with the codec in the generation byte (buf NULL: none),
// and played back here too under cl_voip_test
static void S_Voip_SendOpus(unsigned char clc, sizebuf_t *buf, unsigned char seq,
	unsigned char *packets, unsigned int bytes)
{
	unsigned int pos, len;

	for (pos = 0; pos + 2 <= bytes; pos += 2 + len, seq += VOIP_OPUS_FRAME / VOIP_OPUS_SEQ_STEP) {
		len = packets[pos] | (packets[pos + 1] << 8);
		if (!len) {
			continue;
		}
		if (cl_voip_test.integer) {
			S_Voip_Decode(cl.playernum & (MAX_CLIENTS - 1), VOIP_OPUS, voice.generation & 0x0f, seq,
				packets + pos + 2, len);
		}
		if (buf && buf->maxsize - buf->cursize < (int)len + 5) {
			buf = NULL; // full: the rest isn't sent
		}
		if (!buf) {
			continue;
		}
		MSG_WriteByte(buf, clc);
		MSG_WriteByte(buf, (VOIP_OPUS << 4) | (voice.generation & 0x0f));
		MSG_WriteByte(buf, seq);
		MSG_WriteShort(buf, len);
		SZ_Write(buf, packets + pos + 2, len);
	}
}

// Keeps the last of the packets S_Voip_Transmit didn't send
static void S_Voip_KeepPreroll(const unsigned char *packets, unsigned int bytes)
{
	unsigned int pos, len;

	for (pos = 0; pos + 2 <= bytes; pos += len) {
		len = 2 + (packets[pos] | (packets[pos + 1] << 8));
		if (voice.prerolls == VOIP_PREROLL) {
			voice.prerolls--;
			memmove(voice.preroll, voice.preroll + 1, voice.prerolls * sizeof(voice.preroll[0]));
		}
		memcpy(voice.preroll[voice.prerolls].data, packets + pos, len);
		voice.preroll[voice.prerolls].bytes = len;
		voice.prerolls++;
	}
}

// Sends the last of what was kept that leaves room for the packets after it, the first of which has seq
static void S_Voip_SendPreroll(unsigned char clc, sizebuf_t *buf, unsigned char seq, int reserved)
{
	unsigned int i = 0;

	if (buf) {
		for (i = voice.prerolls; i > 0; i--) {
			reserved += voice.preroll[i - 1].bytes + 3;
			if (buf->maxsize - buf->cursize < reserved) {
				break;
			}
		}
	}
	seq -= (voice.prerolls - i) * (VOIP_OPUS_FRAME / VOIP_OPUS_SEQ_STEP);
	for (; i < voice.prerolls; i++, seq += VOIP_OPUS_FRAME / VOIP_OPUS_SEQ_STEP) {
		S_Voip_SendOpus(clc, buf, seq, voice.preroll[i].data, voice.preroll[i].bytes);
	}
	voice.prerolls = 0;
}

// What comes after this is a recording of its own, for those who hear it too
static void S_Voip_NewRecording (void)
{
	voice.recording = voice.given;
	voice.restart = true;
	voice.muted = false;
	voice.dumps = 0;
	voice.prerolls = 0;
	voice.generation++;
	voice.encsequence = 0;
}

// If the thread has frames of this recording, finished or not, that haven't been taken back
static qbool S_Voip_FramesLeft (void)
{
	return voice.given != voice.taken && voice.given != voice.recording;
}

// Reads the microphone and gives the thread the frames that are complete, when it has room.
// Sending only takes back what is finished, so this is called every frame, not just before a move.
static void S_Voip_Capture (int minbytes)
{
	unsigned int got, encpos, framebytes = voice.encframesize * 2;
	voip_frame_t *frame;

	if (SDL_GetAudioStreamAvailable (voice.driverctx) > VOIP_STALE * voice.encsamplerate * 2) {
		S_Voip_DropCaptured ();
		S_Voip_NewRecording ();
	}

	if (cl_voip_micamp.value <= 0)
		voice.muted = true;
	got = S_CaptureDriverUpdate (voice.driverctx, voice.capturebuf + voice.capturepos, minbytes, sizeof (voice.capturebuf) - voice.capturepos);
	if (voice.muted)
		memset (voice.capturebuf + voice.capturepos, 0, got);
	voice.capturepos += got;
	if (got && voice.capturepos < sizeof (voice.capturebuf) && cl_voip_micamp.value > 0)	/*it has no more from then*/
		voice.muted = false;

#ifdef MVD_PEXT1_VOICEPACKETS
	if (CL_VoiceTargetPending ()) {
		/*it's kept until the server knows who it is for, but not for long*/
		if (voice.capturepos == sizeof (voice.capturebuf))
			voice.capturepos = 0;
		return;
	}
#endif

	for (encpos = 0; voice.capturepos - encpos >= framebytes && voice.given - voice.taken < VOIP_FRAMES; encpos += framebytes) {
		frame = &voice.frames[voice.given++ % VOIP_FRAMES];
		memcpy (frame->pcm, voice.capturebuf + encpos, framebytes);
		frame->micamp = cl_voip_micamp.value;
		frame->bitrate = bound (VOIP_OPUS_MIN_BITRATE, cl_voip_bitrate.integer, VOIP_OPUS_MAX_BITRATE);
		frame->restart = voice.restart;
		voice.restart = false;
		SDL_SignalSemaphore (voice.work);
	}
	memmove (voice.capturebuf, voice.capturebuf + encpos, voice.capturepos - encpos);
	voice.capturepos -= encpos;
}

// Called just prior to sending command to server
void S_Voip_Transmit (unsigned char clc, sizebuf_t *buf)
{
	unsigned char outbuf[1024];
	unsigned int outpos;//in bytes
	unsigned char initseq;//in frames
	unsigned int samps;
	voip_frame_t *frame;
	float level;
	qbool heard = false;//a frame of speech
	unsigned int heardpos = 0, heardsamps = 0;//in outbuf and captured, before the first such frame
	qbool quiet;
	qbool canwrite = buf && cl_voip_play.integer && (cls.fteprotocolextensions2 & FTE_PEXT2_VOICECHAT);
	qbool voipsendenable = canwrite || cl_voip_test.integer;

	if (!voipsendenable) {
		if (voice.inited)	/*called every frame while disconnected: nothing to free most of the time*/
			S_Capture_Shutdown();
		return;
	}

	voipsendenable = cl_voip_send.integer > 0;

	if (voice.driverctx && (voice.enccodec != S_Voip_Codec () || voice.inputdevice != s_inputdevice.integer || (canwrite && !voice.online))) {
		/*the codec or the microphone changed: capture again. or it was only a test until now, which nobody else should hear*/
		S_Voip_CloseCapture ();
		voice.capturepos = 0;
		voice.keeps = 0;
		voice.wantsend = false;
		voicevolumemod = 1;
	}
	voice.online = canwrite;

	if (!voice.driverctx) {
		voice.voiplevel = -1;
		/*only init the first time capturing is requested*/
		if (!voipsendenable)
			return;

		/*see if we can init the codecs...*/
		if (!S_Voip_Init ())
			return;

		S_Voip_OpenCapture ();
	}

	/*couldn't init a driver?*/
	if (!voice.driverctx) {
		return;
	}

	if (!voipsendenable && voice.wantsend) {
		voice.wantsend = false;
		S_Voip_Capture (1);
		S_CaptureDriverStop (voice.driverctx);
		/*note: we still grab audio to flush everything that was captured while it was active*/
	}
	else if (voipsendenable && !voice.wantsend) {
		voice.wantsend = true;
		/*if we were actually still sending, it was probably only off for a single frame, in which case don't reset it*/
		if (!voice.capturepos && !S_Voip_FramesLeft ())
			S_Voip_NewRecording ();
		else
			S_Voip_Capture (1);
		S_CaptureDriverStart (voice.driverctx);

		voicevolumemod = cl_voip_capturingvol.value;
	}

	S_Voip_Capture (voice.encframesize * 2);
	if (!voice.wantsend && voice.capturepos < voice.encframesize * 2) {
		voice.capturepos = 0;
		if (!S_Voip_FramesLeft ()) {
			voice.voiplevel = -1;
			voicevolumemod = 1;
			return;
		}
	}

	while (SDL_TryWaitSemaphore (voice.done))
		voice.finished++;

	initseq = voice.encsequence;
	level = 0;
	for (samps = 0, outpos = 0; voice.taken != voice.finished; voice.taken++) {
		frame = &voice.frames[voice.taken % VOIP_FRAMES];
		if ((int)(voice.taken - voice.recording) < 0) {
			continue;	/*from an earlier recording*/
		}
		if (outpos + frame->bytes > sizeof (outbuf)) {
			break;
		}
		if (samps && voice.finished - voice.taken == 1) {
			break;	/*the last one goes with the next packet, for that covers for one frame if this is lost*/
		}
		if (voice.findsspeech && frame->speech >= cl_voip_vad_speech.value && !heard) {
			heard = true;
			heardpos = outpos;
			heardsamps = samps;
		}
		/*with Opus one packet a message, as FTE sends them: kept here and sent by S_Voip_SendOpus*/
		memcpy (outbuf + outpos, frame->data, frame->bytes);
		outpos += frame->bytes;
		samps += voice.encframesize;
		level += frame->level;
		voice.encsequence += voice.enccodec == VOIP_OPUS ? VOIP_OPUS_FRAME / VOIP_OPUS_SEQ_STEP : 1;
	}

	if (samps) {
		float nl = (3000 * level) / (32767.0f * 32767 * samps);

		voice.voiplevel = (voice.voiplevel * 7 + nl) / 8;
		quiet = voice.voiplevel < cl_voip_vad_threshhold.integer;
		if (voice.findsspeech) {
			/*knows speech from noise, and quiet speech counts too*/
			quiet = !heard;
		}
		if (quiet && !(cl_voip_send.integer & 2)) {
			/*try and dump it, it was too quiet or not speech, and they're not pressing +voip*/
			if (voice.keeps > samps) {
				/*but not instantly*/
				voice.keeps -= samps;
			}
			else {
				if (voice.enccodec == VOIP_OPUS)
					S_Voip_KeepPreroll (outbuf, outpos);
				outpos = 0;
				voice.dumps += samps;
				voice.keeps = 0;
			}
		}
		else {
			if (voice.findsspeech && !voice.keeps && !(cl_voip_send.integer & 2)) {
				/*it opens at that frame, no more than the preroll is sent from before it*/
				S_Voip_KeepPreroll (outbuf, heardpos);
				outpos -= heardpos;
				memmove (outbuf, outbuf + heardpos, outpos);
				initseq += heardsamps / VOIP_OPUS_SEQ_STEP;
				samps -= heardsamps;
			}
			voice.keeps = voice.encsamplerate * cl_voip_vad_delay.value;
		}

		if (outpos) {
			if (voice.dumps > voice.encsamplerate / 4) {
				voice.generation++;
			}
			voice.dumps = 0;
		}
	}

	if (voice.enccodec == VOIP_OPUS) {
		if (outpos)
			S_Voip_SendPreroll (clc, canwrite ? buf : NULL, initseq, outpos + 3 * (samps / voice.encframesize));
		S_Voip_SendOpus (clc, canwrite ? buf : NULL, initseq, outbuf, outpos);
		outpos = 0;	/*sent as packets of their own*/
	}
	if (outpos && cl_voip_test.integer) {
		S_Voip_Decode (cl.playernum & (MAX_CLIENTS - 1), VOIP_SPEEX_OLD, voice.generation & 0x0f, initseq,
			outbuf, outpos);
	}
	if (outpos && canwrite && buf->maxsize - buf->cursize >= outpos + 4) {
		MSG_WriteByte (buf, clc);
		MSG_WriteByte (buf, (voice.generation & 0x0f)); /*gonna leave that nibble clear here... in this version, the client will ignore packets with those bits set. can use them for codec or something*/
		MSG_WriteByte (buf, initseq);
		MSG_WriteShort (buf, outpos);
		SZ_Write (buf, outbuf, outpos);
	}
}

// Called when VOIP playback is toggled - pass stop/start to server
static void S_Voip_Play_Callback (cvar_t *var, char *string, qbool *cancel)
{
	if (!atoi (string))
		S_Voip_ClearAll ();
	if (cls.fteprotocolextensions2 & FTE_PEXT2_VOICECHAT) {
		if (atoi (string))
			CL_SendClientCommand (true, "unmuteall");
		else
			CL_SendClientCommand (true, "muteall");
	}
}

// Add to the ignore list
void S_Voip_Ignore (unsigned int slot, qbool ignore)
{
	if (cls.fteprotocolextensions2 & FTE_PEXT2_VOICECHAT) {
		CL_SendClientCommand (true, "vignore %i %i", slot, ignore);
	}
}

// +voip
static void S_Voip_Enable_f (void)
{
	Cvar_SetValue (&cl_voip_send, cl_voip_send.integer | 2);
}

// -voip
static void S_Voip_Disable_f (void)
{
	Cvar_SetValue (&cl_voip_send, cl_voip_send.integer & ~2);
}

// voip_volume <userid | name> [0 - 2]
static void S_Voip_Volume_f(void)
{
	int slot;

	if (Cmd_Argc() != 2 && Cmd_Argc() != 3) {
		Con_Printf("Usage: %s <userid | name> [0 - 2]\n", Cmd_Argv(0));
		return;
	}
	slot = Player_StringtoSlot(Cmd_Argv(1), true, true);
	if (slot < 0) {
		Con_Printf("%s : no player %s\n", Cmd_Argv(0), Cmd_Argv(1));
		return;
	}
	if (Cmd_Argc() == 3) {
		strlcpy(voip_volume[slot].name, cl.players[slot].name, sizeof(voip_volume[slot].name));
		voip_volume[slot].amp = bound(0, Q_atof(Cmd_Argv(2)), 2);
	}
	Con_Printf("%s : %s %.2f\n", Cmd_Argv(0), cl.players[slot].name, S_Voip_PlayerVolume(slot));
}

// 
void S_Voip_RegisterCvars (void)
{
	Cvar_SetCurrentGroup (CVAR_GROUP_SOUND);
	Cvar_Register (&s_inputdevice);
	Cvar_Register (&cl_voip_send);
	Cvar_Register (&cl_voip_vad_threshhold);
	Cvar_Register (&cl_voip_vad_speech);
	Cvar_Register (&cl_voip_vad_delay);
	Cvar_Register (&cl_voip_capturingvol);
	Cvar_Register (&cl_voip_play);
	Cvar_Register (&cl_voip_micamp);
	Cvar_Register (&cl_voip_demorecord);
	Cvar_Register (&cl_voip_showmeter);
	Cvar_Register (&cl_voip_showmeter_x);
	Cvar_Register (&cl_voip_showmeter_y);
	Cvar_Register (&cl_voip_codec);
	Cvar_Register (&cl_voip_bitrate);
	Cvar_Register (&cl_voip_test);
	Cvar_Register (&cl_voip_demo_tracked);

	Cmd_AddCommand ("+voip", S_Voip_Enable_f);
	Cmd_AddCommand ("-voip", S_Voip_Disable_f);
	Cmd_AddCommand ("voip_volume", S_Voip_Volume_f);
}

// Called after new serverdata received
void S_Voip_MapChange (void)
{
	Cvar_ForceCallback (&cl_voip_play);
}

int S_Voip_Loudness(void)
{
	qbool ignorevad = cl_voip_showmeter.integer == 2;

	if (!voice.driverctx || (!ignorevad && voice.dumps))
		return -1;
	if (voice.voiplevel > 100)
		return 100;
	return voice.voiplevel;
}

qbool S_Voip_ShowMeter (int* x, int* y)
{
	*x = cl_voip_showmeter_x.integer + 10;
	*y = cl_voip_showmeter_y.integer + vid.height - 8 - 10;

	return cl_voip_showmeter.integer;
}

qbool S_Voip_Speaking(unsigned int plno)
{
	if (!snd_initialized) {
		return false;
	}

	if (plno == cl.playernum) {
		if (voice.findsspeech && voice.voiplevel >= 0 && !voice.dumps) {
			return true;
		}
		return (!voice.findsspeech && voice.voiplevel >= cl_voip_vad_threshhold.integer) || (cl_voip_send.integer & 2);
	}

	return plno < MAX_CLIENTS && voice.lastspoke[plno] > cls.realtime;
}

void S_Capture_Shutdown(void)
{
	S_Voip_CloseCapture ();
	S_Voip_ShutdownSpeex ();
	S_Voip_ShutdownOpus ();
	memset(&voice, 0, sizeof(voice));
}

#endif

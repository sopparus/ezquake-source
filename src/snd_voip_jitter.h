/*
Copyright (C) 2026 ezQuake team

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
// snd_voip_jitter.h -- one speaker's Opus packets, held briefly so they play evenly

#ifndef EZQUAKE_SND_VOIP_JITTER_H
#define EZQUAKE_SND_VOIP_JITTER_H

#include <opus.h>

#define VOIP_JITTER_RATE 48000
#define VOIP_JITTER_MAX_SAMPLES 5760 // 120 ms, the longest an Opus packet decodes to
#define VOIP_JITTER_MAX_STEPS 128 // 320 ms, the most that waits whatever arrives
#define VOIP_JITTER_PACKETS VOIP_JITTER_MAX_STEPS // the shortest last a step
#define VOIP_JITTER_MAX_BYTES 1024
#define VOIP_JITTER_QUEUE 0.030 // seconds of decoded voice to keep with the mixer, when frames are short
#define VOIP_JITTER_QUEUE_MAX 0.150

typedef struct voip_jitter_packet_s {
	qbool used;
	qbool restart; // the sender's encoder started over here
	int step;      // when it plays, in 2.5 ms steps
	int steps;     // how long it lasts
	double arrived;
	int bytes;
	unsigned char data[VOIP_JITTER_MAX_BYTES];
} voip_jitter_packet_t;

// All zeros is an empty buffer
typedef struct voip_jitter_s {
	voip_jitter_packet_t packets[VOIP_JITTER_PACKETS];

	// what has arrived
	qbool running; // the next packet can follow on from the newest; if not, nothing waits or plays
	unsigned char generation;
	int offset;       // from the sender's sequence to our steps
	int newest;       // step of the newest packet...
	double newest_at; // ...and when it came
	int end;          // step after the newest packet
	float jitter;     // ms, how unevenly they arrive
	float late;       // ms, the latest one came after the one before it, forgotten slowly

	// what is played
	qbool playing;
	double start_at; // not before this, when not playing
	int next;        // step to play next
	int concealed;   // steps covered since the last real packet
	int ahead;       // those of them played with nothing in the buffer, before next was known to be lost
	int since_cut;   // packets played since sound was taken out of one
	qbool cutting;   // until little more than needed waits
	float spare;     // ms, the least left beyond the wait...
	int spare_count; // ...over this many packets
} voip_jitter_t;

void VoipJitter_Put(voip_jitter_t *jitter, unsigned char generation, unsigned char sequence,
	const unsigned char *data, int bytes, double now);

// Forgets everything, for another speaker or a jump in time
void VoipJitter_Clear(voip_jitter_t *jitter);

// The next packet must not be taken as following the ones before it
void VoipJitter_Break(voip_jitter_t *jitter);

// Decodes what plays next into pcm (VOIP_JITTER_MAX_SAMPLES); returns the samples, 0 for silence
int VoipJitter_Get(voip_jitter_t *jitter, OpusDecoder *decoder, short *pcm, double now);

#endif

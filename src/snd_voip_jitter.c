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
// snd_voip_jitter.c -- one speaker's Opus packets, held briefly so they play evenly
//
// A speaker starts playing once their first packet has waited a little, longer
// the more unevenly their packets arrive. A missing packet is recovered from
// the one after it when the sender included a copy (Opus in-band FEC), else
// concealed. A stall leaves the buffer deep; it gets back by merging packets.

#include "quakedef.h"

#ifdef FTE_PEXT2_VOICECHAT

#include "snd_voip_jitter.h"

#define STEP_SAMPLES (VOIP_JITTER_RATE / 400) // FTE counts the sequence in 2.5 ms steps
#define STEP_MS 2.5f
#define STEPS_PER_SECOND 400

#define WAIT_MIN 20.0f     // ms the first packet waits, besides VOIP_JITTER_QUEUE...
#define WAIT_MAX 240.0f    // ...and at most...
#define WAIT_JITTER 2.5f   // ...growing by this many times the jitter, or to what the latest one needed...
#define WAIT_LATE 60.0f    // ...which is believed by this much more each time it happens...
#define LATE_STEPS 6400    // ...and mostly forgotten after 16 seconds
#define RUN_GAP 0.3        // seconds without a packet; the sequence wraps at 0.64, so don't trust it past this
#define IDLE_END 0.01      // seconds without a packet, besides the wait and what the newest lasts, that mean they stopped talking
#define CONCEAL_STEPS 8    // 20 ms is covered at a time...
#define MAX_CONCEAL 24     // ...up to 60 ms in a row
#define MERGE_SLACK 60.0f  // ms deeper than needed before packets are merged...
#define MERGE_DONE 15.0f   // ...and where it stops
#define MERGE_WINDOW 50    // so many packets in a row with any to spare also start it
#define MERGE_EVERY 5      // packets between merges, unless it's quiet
#define MERGE_QUIET 260.0f // RMS below which it's quiet (-42 dBFS)

static float VoipJitter_Wait(const voip_jitter_t *jitter)
{
	float wait = WAIT_MIN + WAIT_JITTER * jitter->jitter;

	return bound(WAIT_MIN, max(wait, jitter->late), WAIT_MAX);
}

static double VoipJitter_StartTime(const voip_jitter_t *jitter, double arrived)
{
	return arrived + VOIP_JITTER_QUEUE + VoipJitter_Wait(jitter) / 1000;
}

static voip_jitter_packet_t *VoipJitter_Earliest(voip_jitter_t *jitter)
{
	voip_jitter_packet_t *earliest = NULL;
	int i;

	for (i = 0; i < VOIP_JITTER_PACKETS; i++) {
		voip_jitter_packet_t *packet = &jitter->packets[i];

		if (packet->used && (!earliest || packet->step < earliest->step)) {
			earliest = packet;
		}
	}
	return earliest;
}

// Steps of voice waiting, pauses not counted
static int VoipJitter_Depth(const voip_jitter_t *jitter)
{
	int i, steps = 0;

	for (i = 0; i < VOIP_JITTER_PACKETS; i++) {
		if (jitter->packets[i].used) {
			steps += jitter->packets[i].steps;
		}
	}
	return steps;
}

void VoipJitter_Clear(voip_jitter_t *jitter)
{
	memset(jitter, 0, sizeof(*jitter));
}

void VoipJitter_Break(voip_jitter_t *jitter)
{
	jitter->running = false;
}

void VoipJitter_Put(voip_jitter_t *jitter, unsigned char generation, unsigned char sequence,
	const unsigned char *data, int bytes, double now)
{
	voip_jitter_packet_t *packet;
	double elapsed = now - jitter->newest_at;
	qbool restart = false;
	float late, forget;
	int samples, step, steps, i;

	if (bytes <= 0 || bytes > VOIP_JITTER_MAX_BYTES) {
		return;
	}
	samples = opus_packet_get_nb_samples(data, bytes, VOIP_JITTER_RATE);
	if (samples <= 0 || samples > VOIP_JITTER_MAX_SAMPLES) {
		return;
	}
	steps = samples / STEP_SAMPLES;
	forget = bound(0, elapsed * STEPS_PER_SECOND, LATE_STEPS) / LATE_STEPS;
	jitter->late -= jitter->late * forget;
	jitter->jitter -= jitter->jitter * forget;

	if (!jitter->running || jitter->generation != generation || elapsed < 0 || elapsed > RUN_GAP) {
		// after whatever is still waiting, with the pause in between
		step = jitter->end + (int)(bound(0, elapsed, 1) * STEPS_PER_SECOND);
		step = max(step, jitter->next);
		jitter->offset = step - sequence;
		jitter->generation = generation;
		jitter->running = true;
		restart = true;
	}
	else {
		// the sequence is a byte: of the steps it can mean, the one nearest what the clock says
		int expected = jitter->newest + (int)(elapsed * STEPS_PER_SECOND);

		step = expected + (signed char)(unsigned char)(sequence + jitter->offset - expected);
		if (step <= jitter->newest) {
			return; // a repeat: the netchan drops what comes out of order
		}
		late = elapsed * 1000 - (step - jitter->newest) * STEP_MS;
		jitter->jitter += (fabs(late) - jitter->jitter) / 16;
		jitter->late = max(jitter->late, min(late, jitter->late + WAIT_LATE));
	}
	jitter->newest = step;
	jitter->newest_at = now;
	jitter->end = step + steps;

	if (jitter->playing && step + steps <= jitter->next) {
		return; // too late, it has been concealed
	}

	packet = VoipJitter_Earliest(jitter);
	if (!jitter->playing && !packet) {
		jitter->start_at = VoipJitter_StartTime(jitter, now);
	}
	while (packet && VoipJitter_Depth(jitter) + steps > VOIP_JITTER_MAX_STEPS) { // full: the earliest give way
		qbool dropped_restart = packet->restart;

		packet->used = false;
		packet = VoipJitter_Earliest(jitter);
		if (packet) {
			packet->restart |= dropped_restart;
			if (jitter->playing) {
				jitter->next = packet->step;
			}
		}
	}
	for (i = 0; jitter->packets[i].used; i++) {
	}
	packet = &jitter->packets[i];
	packet->used = true;
	packet->restart = restart;
	packet->step = step;
	packet->steps = steps;
	packet->arrived = now;
	packet->bytes = bytes;
	memcpy(packet->data, data, bytes);
}

// A packet that is due, decoded and its place freed
static int VoipJitter_Decode(voip_jitter_t *jitter, voip_jitter_packet_t *packet, OpusDecoder *decoder, short *pcm)
{
	int samples;

	if (packet->restart) {
		opus_decoder_ctl(decoder, OPUS_RESET_STATE);
	}
	samples = opus_decode(decoder, packet->data, packet->bytes, pcm, VOIP_JITTER_MAX_SAMPLES, 0);
	jitter->next = packet->step + packet->steps;
	jitter->concealed = 0;
	jitter->ahead = 0;
	packet->used = false;
	return max(samples, 0);
}

static qbool VoipJitter_Quiet(const short *pcm, int samples)
{
	float sum = 0;
	int i;

	for (i = 0; i < samples; i++) {
		sum += (float)pcm[i] * pcm[i];
	}
	return sum < MERGE_QUIET * MERGE_QUIET * samples;
}

// When more waits than is needed, the packet after this one is faded in over it: two in the time of the longer.
// Returns the samples there are then
static int VoipJitter_Merge(voip_jitter_t *jitter, OpusDecoder *decoder, short *pcm, int samples)
{
	voip_jitter_packet_t *packet = VoipJitter_Earliest(jitter);
	float excess = VoipJitter_Depth(jitter) * STEP_MS - VoipJitter_Wait(jitter);
	short second[VOIP_JITTER_MAX_SAMPLES];
	int i, length, overlap, start;

	jitter->since_merge++;
	jitter->spare = jitter->spare_count ? min(jitter->spare, excess) : excess;
	if (excess > MERGE_SLACK) {
		jitter->merging = true;
	}
	if (++jitter->spare_count == MERGE_WINDOW) {
		jitter->merging |= jitter->spare > 0;
		jitter->spare_count = 0;
	}
	if (!jitter->merging || !packet || packet->restart || packet->step != jitter->next) {
		return samples;
	}
	length = packet->steps * STEP_SAMPLES;
	overlap = min(samples, length);
	start = samples - overlap;
	excess -= overlap / STEP_SAMPLES * STEP_MS;
	if (excess < 0 || (jitter->since_merge < MERGE_EVERY && !VoipJitter_Quiet(pcm, samples))) {
		return samples;
	}
	if (VoipJitter_Decode(jitter, packet, decoder, second) != length) {
		return samples;
	}
	for (i = 0; i < overlap; i++) {
		pcm[start + i] += (second[i] - pcm[start + i]) * (i + 0.5f) / overlap;
	}
	for (; i < length; i++) {
		pcm[start + i] = second[i];
	}
	jitter->since_merge = 0;
	jitter->merging = excess > MERGE_DONE;
	return max(samples, length);
}

int VoipJitter_Get(voip_jitter_t *jitter, OpusDecoder *decoder, short *pcm, double now)
{
	voip_jitter_packet_t *packet;
	int samples, gap;

	while (true) {
		packet = VoipJitter_Earliest(jitter);

		if (!jitter->playing) {
			// late ones often come together, and then there is nothing more to wait for
			if (!packet) {
				jitter->running &= now - jitter->newest_at <= RUN_GAP;
				return 0;
			}
			if (now < jitter->start_at
				&& (packet->step == jitter->newest || VoipJitter_Depth(jitter) * STEP_MS < VOIP_JITTER_QUEUE * 1000 + VoipJitter_Wait(jitter))) {
				return 0;
			}
			jitter->playing = true;
			jitter->next = packet->step;
			jitter->concealed = 0;
			jitter->ahead = 0;
			jitter->merging = false;
			jitter->spare_count = 0;
		}

		if (!packet) {
			if (now - jitter->newest_at > IDLE_END + (jitter->end - jitter->newest) * STEP_MS / 1000 + VoipJitter_Wait(jitter) / 1000 || jitter->concealed >= MAX_CONCEAL) {
				jitter->playing = false;
				return 0;
			}
			// most likely late, not lost: it still plays when it comes, and the next ones have longer to arrive
			jitter->concealed += CONCEAL_STEPS;
			jitter->ahead += CONCEAL_STEPS;
			samples = opus_decode(decoder, NULL, 0, pcm, CONCEAL_STEPS * STEP_SAMPLES, 0);
			return max(samples, 0);
		}

		gap = packet->step - jitter->next;
		if (gap > 0 && jitter->ahead) {
			// lost after all, and this much of it has been covered
			gap = min(gap, jitter->ahead);
			jitter->next += gap;
			jitter->ahead = 0;
			continue;
		}
		if (gap > 0 && (packet->restart || jitter->concealed + gap > MAX_CONCEAL)) {
			// a pause, or too much lost to cover: what follows starts over
			jitter->playing = false;
			jitter->start_at = VoipJitter_StartTime(jitter, packet->arrived);
			continue;
		}
		if (gap > 0) {
			break;
		}

		samples = VoipJitter_Decode(jitter, packet, decoder, pcm);
		if (samples) {
			return VoipJitter_Merge(jitter, decoder, pcm, samples);
		}
	}

	// Something is missing. The packet after it may have a copy of what was just before itself;
	// Opus conceals what the copy doesn't cover.
	samples = opus_decode(decoder, packet->data, packet->bytes, pcm, gap * STEP_SAMPLES, 1);
	jitter->next += gap;
	jitter->concealed += gap;
	return max(samples, 0);
}

#endif

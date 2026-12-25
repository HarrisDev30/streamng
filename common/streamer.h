#ifndef STREAMER_H
#define STREAMER_H

/* Start/stop the PS5 -> RTMP(S) stream in background threads. */

#include "scene_enc.h"

#define STREAMER_MAX_OUT 4

/* One encode goes to every destination; each has its own connection, queue,
 * congestion handling and reconnects, so a slow one can't hold back another. */
typedef struct {
  char name[16];   /* "twitch", "youtube", "facebook", "tiktok" (log lines and status) */
  char url[512];   /* rtmps://ingest.global-contribute.live-video.net/app */
  char key[512];   /* stream key (+ "?bandwidthtest=true" for a Twitch test); wiped after use */
} streamer_dest_t;

typedef struct {
  streamer_dest_t out[STREAMER_MAX_OUT];
  int n_out;
  long bitrate_kbps;
  int height;          /* 720, 1080, or 1440 (2560x1440; falls back to 1080 if the PS5 won't capture it); 2160 = capture test */
  int fps;             /* 30 or 60 (default 60) */
  int audio_kbps;      /* AAC bitrate in kbps: 128, 160, 192, 256 (default 160) */
  int congested_ms;    /* send-queue drop threshold in ms (default 1000; 400 = low latency) */
  int dynamic_bitrate; /* 1 = OBS-style auto step-down on congestion */
} streamer_cfg_t;
#define STREAMER_MAX_KBPS 20000

typedef struct {
  char name[16];
  int connected, tls;
  long reconnects, video_dropped, queue_ms;
  double kbps;
  char last_error[160];
} streamer_out_status_t;

typedef struct {
  int running, connected, tls, paused;
  int brb_manual;   /* button is on */
  int brb_reason;   /* while paused: 1 button, 2 game not in front, 0 capture blocked */
  char scene[24];   /* while paused: id of the scene on screen ("" = built-in "Be right back") */
  int mic_live;     /* audio comes from the PS5's mic mix right now */
  int mic_ducking;  /* the mic is separated: game at full level, ducked while talking */
  int voice;        /* (ducking) talking right now */
  float mic_db;     /* (ducking) recent mic level, dBFS */
  float duck_now_db;/* (ducking) current game gain, dB */
  int mix_fallback; /* (ducking) feeds not lining up: sending the plain PS5 mix */
  float mix_cancel_db;
  int mix_offset;
  int mix_lag;      /* (ducking) samples the PS5 mix runs behind the game: 256 with a mic in it, 0 without */
  float mic_threshold_db; /* (ducking) level the mic must pass to count as talking */
  int noise_removal;  /* (ducking) 1 removing background noise from the mic, 0 off, -1 couldn't start */
  float ns_load;      /* (ducking) its CPU time, % of one core */
  long uptime_s, frames, reconnects, video_dropped, queue_ms, silence_chunks, audio_errors, pauses;
  long encode_kbps; /* current encoder target bitrate (may step down with dynamic_bitrate) */
  double fps, kbps, audio_s;
  char last_error[160];
  int height;       /* the stream's picture height now: 1080 or 1440 */
  int res_fallback; /* 1440p was asked for, the PS5 would only capture 1080p */
  int mic_off_hires; /* the mic is on, but a 1440p stream carries game audio only */
  /* Per destination. The fields above add them up: connected = any is up,
   * tls = every connected one is encrypted, kbps and counts are totals,
   * queue_ms is the largest. */
  int n_out;
  streamer_out_status_t out[STREAMER_MAX_OUT];
} streamer_status_t;

int streamer_start(const streamer_cfg_t *cfg); /* -1 if already running */
void streamer_stop(const char *why);           /* blocks until stopped */
void streamer_status(streamer_status_t *s);

/* "Be right back": manual switch, and automatic when the game isn't in front
 * (default on). Both may be set before or during a stream. */
void streamer_set_brb(int on);
void streamer_set_auto_brb(int on);

/* Scenes: what is shown instead of the game, per reason. Each slot holds a
 * clip (NULL = the built-in "Be right back" clip) and what viewers hear while
 * it is up. The streamer takes ownership of clip and frees the one it
 * replaces; safe to call at any time, also while that clip is on screen
 * (the switch happens on the next frame, starting on the clip's keyframe). */
enum { STREAMER_SLOT_MANUAL, STREAMER_SLOT_AWAY, STREAMER_SLOT_BLOCKED, STREAMER_SLOTS };
enum { SCENE_AUDIO_SILENT, SCENE_AUDIO_GAME, SCENE_AUDIO_MIC };
/* in: the scene's fade-in from black (may be NULL), played once each time
 * the scene comes on; ownership passes to the streamer like clip's. */
void streamer_set_scene(int slot, scene_clip_t *clip, scene_clip_t *in, scene_clip_t *clip_hi, scene_clip_t *in_hi,
                        int audio, const char *id);
/* Optional looping 48 kHz stereo int16 PCM file on SSD for a scene (NULL/"" = none). */
void streamer_set_scene_bgm(int slot, const char *pcm_path);
/* Fades between the game and scenes (default on). Off: hard cuts, as v7.3. */
void streamer_set_transitions(int on);

/* Mic: include the PS5's mic mix (its clip audio, profile 0, needs the PS5's
 * "Include Your Mic's Audio" setting) instead of game audio only (profile 5).
 * Mute switches back to game audio until unmuted. Both work live. */
void streamer_set_mic(int on);
/* Test (settings API "audio_swap"): 1440p streams open the mic mix and game
 * feeds under profile 165 before the video takes 182. */
void streamer_set_audio_swap(int on);
/* Test (settings API "test_hi30"): 1440p streams run at 30 fps on profile 165. */
void streamer_set_test_hi30(int on);
void streamer_set_mic_mute(int mute);
int streamer_mic_muted(void);
int streamer_mic_unavailable(void); /* profile 0 wouldn't open; retrying */
/* Ducking: game gain while you talk (dB, <= 0; 0 = off) and mic gain (dB). */
void streamer_set_mic_levels(float duck_db, float mic_gain_db);
/* Overall game audio gain (dB, -30 to +6; 0 = unity). */
void streamer_set_game_gain(float game_gain_db);
/* Ducking feel: fade down / hold / fade back up (ms), quietest level that counts as talking (dBFS). */
void streamer_set_duck_timing(int attack_ms, int hold_ms, int release_ms, float voice_min_db);
/* Remove background noise from the separated mic (RNNoise; default off). */
void streamer_set_noise_removal(int on);

#endif

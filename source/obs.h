#pragma once

#include <stdbool.h>

// Télécommande d'OBS Studio par obs-websocket (protocole v5, intégré à OBS
// depuis la version 28) : WebSocket en clair sur le réseau local, port 4455 par
// défaut. Outils > Réglages du serveur WebSocket dans OBS.

#define OBS_MAX_SCENES 32

typedef enum { OBS_OFF, OBS_CONNECTING, OBS_HANDSHAKE, OBS_READY, OBS_WAIT_RETRY } ObsState;

typedef struct {
	ObsState state;
	char status[96];                     // texte d'état pour l'interface
	int scene_count;
	char scenes[OBS_MAX_SCENES][64];     // de haut en bas, comme dans OBS
	char current_scene[64];
	bool streaming, recording;
	bool has_mic, has_desktop;           // sources audio par défaut d'OBS
	char mic_name[64], desktop_name[64];
	bool mic_muted, desktop_muted;
} ObsInfo;

void obs_start(void);   // (re)connexion avec les réglages de config.ini
void obs_stop(void);
void obs_poll(void);    // à appeler à chaque image
const ObsInfo *obs_info(void);

void obs_set_scene(const char *name);
void obs_toggle_stream(void);
void obs_toggle_record(void);
void obs_toggle_mute(const char *input);

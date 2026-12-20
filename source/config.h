#pragma once

#include <stdbool.h>

// Réglages gardés sur la carte SD : sdmc:/3ds/twitch-3ds/config.ini (clé=valeur).
typedef struct {
	char channel[64];        // chaîne dont on lit le chat (sans '#', en minuscules)
	char access_token[64];   // jetons OAuth du compte Twitch (connexion par code)
	char refresh_token[128];
	char user_id[32];        // compte connecté
	char login[64];
	int scopes_v;            // version des autorisations accordées (voir twitch.c)
	char obs_host[64];       // OBS (mode Deck) : adresse IP du PC, port, mot de passe
	int obs_port;
	char obs_password[128];
	char overlay_url[96];      // serveur d'overlays (vide = https://stream.tsaef.fr)
	char overlay_password[96]; // mot de passe de /admin sur ce serveur
} Config;

extern Config g_config;

void config_load(void);
bool config_save(void);

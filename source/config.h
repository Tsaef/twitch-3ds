#pragma once

#include <stdbool.h>

// Réglages gardés sur la carte SD : sdmc:/3ds/twitch-3ds/config.ini (clé=valeur).
typedef struct {
	char channel[64];  // chaîne dont on lit le chat (sans '#', en minuscules)
} Config;

extern Config g_config;

void config_load(void);
bool config_save(void);

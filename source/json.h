#pragma once

#include <stdbool.h>
#include <stddef.h>

// Lecture minimale de JSON : première occurrence d'une clé, n'importe où.
// Suffisant pour les réponses de l'API Twitch utilisées ici.

bool json_str(const char *json, const char *key, char *out, size_t outsz);
bool json_int(const char *json, const char *key, long *out);
bool json_bool(const char *json, const char *key, bool *out);

// Échappe une chaîne pour l'insérer entre guillemets dans du JSON.
void json_escape(const char *in, char *out, size_t outsz);

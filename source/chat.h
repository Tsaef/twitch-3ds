#pragma once

#include <3ds.h>
#include <stdbool.h>

// Historique du chat, déjà découpé en lignes à la largeur de l'écran du haut.

#define CHAT_TEXT_SCALE 0.5f
#define CHAT_LINE_H 15.0f
#define CHAT_WIDTH 392.0f

typedef struct {
	char badge[16];   // "MOD ", "VIP "... (première ligne d'un message)
	u32 badge_color;
	char name[64];    // "Pseudo: " (première ligne seulement)
	u32 name_color;
	char text[256];   // texte de la ligne
	u32 text_color;
	u32 msg_id;       // pour effacer les messages d'un utilisateur banni
	char user[32];    // login de l'auteur (minuscules)
	char tw_id[40];   // identifiant Twitch du message (pour le supprimer)
	char user_id[24]; // identifiant Twitch de l'auteur (pour timeout / ban)
	bool deleted;
} ChatLine;

void chat_init(void);
// Ajoute un message (découpé en lignes). badge/name peuvent être vides.
void chat_add(const char *user, const char *badge, u32 badge_color, const char *name, u32 name_color,
              const char *text, u32 text_color);
// Identifiants Twitch du dernier message ajouté (pour la modération).
void chat_set_ids(const char *tw_id, const char *user_id);
void chat_delete_msg(const char *tw_id);       // message supprimé par un modérateur
void chat_system(const char *text, u32 color);  // ligne d'information
void chat_clear_user(const char *user);        // /timeout, /ban
void chat_clear_all(void);                     // /clear

int chat_count(void);
const ChatLine *chat_get(int i);  // 0 = la plus ancienne ligne gardée

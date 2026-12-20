#pragma once

#include <stdbool.h>

// Compte Twitch et API Helix, exécutés dans un fil de travail pour ne pas
// figer l'affichage pendant les requêtes réseau.

typedef enum { TW_LOGGED_OUT, TW_CHECKING, TW_WAIT_CODE, TW_LOGGED_IN } TwitchState;

typedef enum {
	ACT_EDIT_INFO,   // arg1 = titre (vide = inchangé), arg2 = id de catégorie (vide = inchangée), arg3 = son nom
	ACT_EMOTE,       // bascule
	ACT_FOLLOWERS,   // bascule
	ACT_POLL,        // arg1 = question, arg2 = choix 1, arg3 = choix 2
	ACT_RAID,        // arg1 = chaîne cible
	ACT_SHIELD,      // bascule
	ACT_SLOW,        // bascule (30 s)
	ACT_SUBS,        // bascule
	ACT_MARKER,
	ACT_CLIP,
	ACT_AD,          // 30 s
	ACT_LOGIN,       // connexion / déconnexion
	ACT_COUNT,
	// Modération d'un message du chat : arg1 = id du message ou de l'auteur,
	// arg2 = durée en secondes (timeout), arg3 = id de la chaîne (room-id)
	ACT_MOD_DELETE = 100,
	ACT_MOD_TIMEOUT,
	ACT_MOD_BAN,
	ACT_MOD_UNBAN,
	ACT_SEARCH_CATEGORY = 200  // arg1 = recherche ; résultats via twitch_take_categories
} TwitchAction;

typedef struct {
	bool known;  // états lus au moins une fois
	bool emote, followers, subs, slow, shield;
} ChatModes;

void twitch_init(void);
void twitch_exit(void);
TwitchState twitch_state(void);
bool twitch_busy(void);
void twitch_user_code(char *out, int outsz);  // code à saisir sur twitch.tv/activate
void twitch_login_name(char *out, int outsz);
ChatModes twitch_modes(void);
// false si la session date d'avant l'ajout des autorisations de modération.
bool twitch_can_moderate(void);
// Lance une action (ignorée si une autre est en cours) ; false si refusée.
bool twitch_action(TwitchAction a, const char *arg1, const char *arg2, const char *arg3);
// Message à afficher (résultat d'une action) ; false s'il n'y en a pas.
bool twitch_take_message(char *out, int outsz);
// true une fois après une connexion réussie (pour basculer le chat sur sa chaîne).
bool twitch_take_just_logged_in(void);
// Résultats d'une recherche de catégorie (une fois) : nombre de résultats (0 = rien de neuf).
int twitch_take_categories(char ids[][32], char names[][96], int max);
// Live en cours sur Twitch (compte connecté) et nombre de spectateurs.
bool twitch_stream(int *viewers);

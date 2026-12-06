#pragma once

#include <stdbool.h>

// Lecture du chat Twitch par IRC (irc.chat.twitch.tv:6667), en anonyme
// (pseudo « justinfan… ») : aucun compte nécessaire pour lire.

typedef enum { IRC_OFF, IRC_CONNECTING, IRC_JOINED, IRC_WAIT_RETRY } IrcState;

void irc_start(const char *channel);  // (re)connexion à une chaîne
void irc_stop(void);
void irc_poll(void);                  // à appeler à chaque image
IrcState irc_state(void);
const char *irc_status_text(void);
const char *irc_room_id(void);  // identifiant Twitch de la chaîne affichée

#pragma once

#include <stdbool.h>

// Télécommande du serveur d'overlays (stream.tsaef.fr, dossier overlay/ du dépôt) :
// pause/reprise des vidéos aléatoires, vidéo au hasard, test de l'alerte de follow.
// Les requêtes partent d'un thread à part pour ne pas figer l'écran.

typedef enum { OV_OFF, OV_UNKNOWN, OV_OK, OV_ERROR } OverlayState;

typedef enum { OVA_SPAM_TOGGLE, OVA_RANDOM_VIDEO, OVA_TEST_FOLLOW } OverlayAction;

void overlay_init(void);
void overlay_exit(void);
void overlay_restart(void);   // après un changement de réglages
OverlayState overlay_state(void);
bool overlay_spam_enabled(void);
// false si une requête est déjà en cours
bool overlay_action(OverlayAction a);
// Dernier résultat d'action à afficher (vide sinon) ; remis à zéro après lecture.
bool overlay_take_message(char *out, int outsz);

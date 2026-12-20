# Twitch 3DS

Gestionnaire de stream Twitch pour (New) Nintendo 3DS :

- **écran du haut** : le chat de la chaîne en direct (pseudos en couleur, badges,
  abonnements/raids, messages supprimés par les modérateurs) ;
- **écran du bas** : les actions rapides du gestionnaire de stream de l'appli
  mobile Twitch (infos du stream, modes du chat, sondage, raid, mode bouclier,
  marqueur, clip, pub).

## Overlays de stream

Le dossier [`overlay/`](overlay/) contient un petit serveur à installer sur un
VPS (Docker) : compteur de followers exact (API Twitch, temps réel), alerte
nouveau follower, et hébergement des autres ressources du stream pour OBS.

## Mode Deck (OBS)

L'onglet **DECK** de l'écran du bas (ou la touche L) transforme la 3DS en
télécommande d'OBS Studio : les scènes en haut (la scène en cours en vert), et
une barre de contrôles séparée en bas : micro, son du PC, enregistrement, et
lancer/arrêter le live (coin en bas à droite, double appui). L'écran du haut
affiche « EN DIRECT » / « REC ». « OBS connecté (régler) » en haut à droite
permet de changer l'adresse ou le mot de passe.

Dans OBS (version 28 ou plus) : *Outils > Paramètres du serveur WebSocket*,
cocher *Activer le serveur WebSocket*, noter l'IP du PC, le port (4455) et le
mot de passe, puis les saisir sur la 3DS (tuile *Réglages OBS*). La 3DS et le
PC doivent être sur le même réseau.

## Commandes

| Touche | Action |
| --- | --- |
| Croix haut/bas | choisir un message du chat |
| A | modérer l'auteur du message choisi (supprimer, timeout, ban, débannir) |
| B | retour / annuler la sélection |
| Stick haut/bas | faire défiler le chat |
| R | revenir en bas du chat |
| L | passer de l'onglet Twitch à l'onglet Deck |
| SELECT | changer de chaîne |
| START | quitter |

La chaîne est gardée dans `sd:/3ds/twitch-3ds/config.ini`.

## Feuille de route

1. Lecture du chat (anonyme, sans compte) + grille d'actions — **en cours**
2. Connexion au compte Twitch (code à saisir sur twitch.tv/activate) et HTTPS (mbedTLS)
3. Actions rapides branchées sur l'API Twitch (Helix)
4. Écrire dans le chat, état du live (spectateurs, durée)
5. Retour vidéo du stream (décodeur H.264 matériel de la New 3DS) — exploratoire

## Compilation

Image Docker `devkitpro/devkitarm` : `make` (→ `twitch-3ds.3dsx`), `make cia`
(→ `twitch-3ds.cia`, nécessite `makerom`). La CI GitHub produit les deux.

## Test sur console

`tools/3ds-test.py` télécharge le dernier build de la CI et l'envoie à la 3DS ;
le journal de l'appli s'affiche sur le PC.

- `.3dsx` : Homebrew Launcher ouvert (touche Y), puis
  `py tools\3ds-test.py --ip <IP de la 3DS>`
- `.cia` : FBI ouvert sur « Remote Install > Receive URLs over the network », puis
  `py tools\3ds-test.py --cia --ip <IP de la 3DS>` ; une fois installé, lancer
  « Twitch 3DS » depuis le menu HOME (le journal arrive tout seul sur le PC).

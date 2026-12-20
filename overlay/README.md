# Overlays de stream (tsaef.fr)

Petit serveur à installer sur le VPS, qui sert les ressources du stream aux
« Sources navigateur » d'OBS, avec les infos de la chaîne lues directement chez
Twitch :

- **`followers.html`** : compteur de followers. C'est le vrai total de la
  chaîne (API Twitch), pas un compteur qui repart d'une valeur enregistrée à
  chaque lancement. Il se met à jour dès qu'un nouveau follow arrive, et le
  total est relu toutes les minutes pour tenir compte des désabonnements.
- **`follow-alert.html`** : bandeau « Merci pour le follow ! » à chaque nouveau
  follower.
- **tes fichiers** : tout ce qui est dans `public/` (images, pages HTML...) est
  servi tel quel, par exemple `https://stream.tsaef.fr/logo.png`.

La page d'accueil (`https://stream.tsaef.fr/`) liste les overlays et leurs
options.

## Installation sur le VPS

Prérequis : Docker (avec `docker compose`) et un serveur web déjà en place
(nginx ou Caddy) pour le HTTPS.

1. **DNS** : chez ton registrar, ajoute un enregistrement `A` pour
   `stream.tsaef.fr` vers l'IP du VPS.
2. **Code** :
   ```sh
   git clone https://github.com/Tsaef/twitch-3ds.git
   cd twitch-3ds/overlay
   docker compose up -d --build
   ```
3. **Connexion Twitch** (une seule fois) :
   ```sh
   docker compose logs -f overlay
   ```
   Le journal affiche « Connexion Twitch : va sur https://www.twitch.tv/activate
   et saisis le code XXXX-XXXX ». Saisis le code, accepte l'autorisation
   (lecture des followers), puis Ctrl+C pour quitter le journal. Les jetons sont
   gardés dans `data/tokens.json` : ne partage pas ce fichier.
4. **HTTPS** : copie `nginx.conf.example` dans `/etc/nginx/sites-available/`
   (ou le bloc de `Caddyfile.example` dans ton Caddyfile), active-le, puis
   `sudo certbot --nginx -d stream.tsaef.fr`. Avec nginx, la section
   `/api/events` est importante, sinon le compteur ne se met pas à jour en
   direct.
5. **Vérifie** : `https://stream.tsaef.fr/` doit afficher « Chaîne tsaef_ :
   20 followers ».

## Dans OBS

*Sources > + > Navigateur*, puis colle par exemple :

```
https://stream.tsaef.fr/followers.html?label=Followers&goal=50&size=40
https://stream.tsaef.fr/follow-alert.html
```

Garde le fond transparent (le CSS personnalisé par défaut d'OBS suffit).

## Mise à jour

```sh
cd twitch-3ds && git pull && cd overlay && docker compose up -d --build
```

## Essai en local (sans Twitch)

```sh
pip install aiohttp
DEMO=1 python app.py      # puis http://127.0.0.1:8787/
```

Le mode démo simule des follows toutes les 10 secondes environ, pratique pour
régler l'apparence des overlays.

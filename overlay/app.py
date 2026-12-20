"""Serveur de ressources de stream (overlays OBS) pour tsaef.fr.

- Sert les fichiers de public/ (pages HTML, images...) à ajouter dans OBS comme
  « Source navigateur ».
- Tient à jour les infos de la chaîne Twitch, directement depuis l'API officielle
  (Helix) : nombre de followers (le vrai total, pas un compteur qui repart d'une
  valeur enregistrée), dernier follower. Les nouveaux follows arrivent en temps
  réel par EventSub ; le total est aussi relu toutes les minutes (désabonnements).
- Les pages reçoivent les mises à jour par /api/events (Server-Sent Events).

Connexion au compte Twitch : au premier lancement, le journal affiche un code à
saisir sur https://www.twitch.tv/activate (même principe que l'appli 3DS). Les
jetons sont gardés dans data/tokens.json.

Variables d'environnement :
  TWITCH_CLIENT_ID  identifiant de l'appli Twitch (client public, pas de secret)
  LISTEN_HOST/PORT  adresse d'écoute (127.0.0.1:8787 derrière le reverse proxy)
  DATA_DIR          dossier des jetons (data/)
  PUBLIC_DIR        dossier des overlays (public/)
  DEMO=1            sans Twitch : compteur simulé, pour essayer les overlays
  ADMIN_PASSWORD    mot de passe de /admin (sinon généré au premier lancement et
                    gardé dans data/admin.json)

Page /admin (protégée par mot de passe) : son et image de l'alerte de follow,
vidéos du « spam » aléatoire (titres, envoi, suppression, fréquence, volume),
boutons de test. Les réglages sont gardés dans data/settings.json et envoyés en
direct aux overlays ouverts dans OBS.
"""

import asyncio
import base64
import copy
import hmac
import json
import logging
import os
import random
import re
import secrets
import time
from pathlib import Path

from aiohttp import ClientSession, WSMsgType, web

CLIENT_ID = os.environ.get("TWITCH_CLIENT_ID", "d25wmpqe3n1dxx0vmw9s51st7c2yhn")
SCOPES = "moderator:read:followers"
DATA_DIR = Path(os.environ.get("DATA_DIR", Path(__file__).parent / "data"))
PUBLIC_DIR = Path(os.environ.get("PUBLIC_DIR", Path(__file__).parent / "public"))
HOST = os.environ.get("LISTEN_HOST", "127.0.0.1")
PORT = int(os.environ.get("LISTEN_PORT", "8787"))
DEMO = os.environ.get("DEMO") == "1"

HELIX = "https://api.twitch.tv/helix"
ID_URL = "https://id.twitch.tv/oauth2"
EVENTSUB_WS = "wss://eventsub.wss.twitch.tv/ws"

log = logging.getLogger("overlay")

SOUND_EXT = {".ogg", ".mp3", ".wav", ".m4a", ".opus", ".webm"}
VIDEO_EXT = {".mp4", ".webm", ".mov", ".m4v"}
IMAGE_EXT = {".gif", ".png", ".jpg", ".jpeg", ".webp"}
MEDIA_DIRS = {"sound": ("sons", SOUND_EXT), "video": ("videos", VIDEO_EXT), "image": ("images", IMAGE_EXT)}

DEFAULT_SETTINGS = {
    "follow": {"sound": "follow.ogg", "volume": 0.8, "image": "herve-follow.gif", "seconds": 8},
    "spam": {
        "enabled": True,
        "min_minutes": 0.2,
        "max_minutes": 15,
        "volume": 0.4,
        "size_min": 300,
        "size_max": 600,
        "videos": {},  # fichier -> {"title": ..., "enabled": bool}
    },
}


def clean_name(name: str) -> str:
    name = Path(name).name
    stem, ext = os.path.splitext(name)
    stem = re.sub(r"[^\w\-]+", "_", stem).strip("_") or "fichier"
    return stem[:60] + ext.lower()


def list_media(kind: str):
    sub, exts = MEDIA_DIRS[kind]
    out = []
    # Fichiers à la racine de public/ (ex. follow.ogg, herve-follow.gif) puis le sous-dossier
    for base, prefix in ((PUBLIC_DIR, ""), (PUBLIC_DIR / sub, sub + "/")):
        if base.is_dir():
            for p in sorted(base.iterdir(), key=lambda p: p.name.lower()):
                if p.is_file() and p.suffix.lower() in exts:
                    out.append({"path": prefix + p.name, "size": p.stat().st_size})
    return out


class Settings:
    """Réglages modifiables depuis /admin (data/settings.json)."""

    def __init__(self):
        self.path = DATA_DIR / "settings.json"
        self.data = copy.deepcopy(DEFAULT_SETTINGS)
        if self.path.exists():
            try:
                saved = json.loads(self.path.read_text())
                for k in self.data:
                    self.data[k].update(saved.get(k, {}))
            except ValueError as e:
                log.warning("settings.json illisible (%s) : réglages par défaut", e)

    def save(self):
        DATA_DIR.mkdir(parents=True, exist_ok=True)
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(json.dumps(self.data, ensure_ascii=False, indent=1))
        tmp.replace(self.path)

    def import_titles(self):
        """Titres de départ : videos/titles.json envoyé avec les vidéos (une seule fois)."""
        f = PUBLIC_DIR / "videos" / "titles.json"
        if self.data["spam"]["videos"] or not f.exists():
            return
        try:
            self.data["spam"]["videos"] = {str(k): {"title": str(v.get("title", "")), "enabled": bool(v.get("enabled", True))}
                                           for k, v in json.loads(f.read_text()).items()}
            self.save()
            log.info("Titres importés depuis videos/titles.json (%d)", len(self.data["spam"]["videos"]))
        except (ValueError, AttributeError) as e:
            log.warning("titles.json illisible : %s", e)

    def public(self):
        """Réglages envoyés aux overlays (vidéos existantes et actives seulement)."""
        self.import_titles()
        d = copy.deepcopy(self.data)
        videos = []
        for v in list_media("video"):
            meta = d["spam"]["videos"].get(v["path"], {})
            if meta.get("enabled", True):
                videos.append({"file": v["path"], "title": meta.get("title") or Path(v["path"]).stem})
        d["spam"]["videos"] = videos
        return d


class State:
    """Infos publiques de la chaîne, diffusées aux overlays."""

    def __init__(self):
        self.data = {"login": None, "followers": None, "latest_follower": None, "updated": None}
        self.clients: set[asyncio.Queue] = set()
        self.settings = Settings()

    def broadcast(self, msg):
        for q in list(self.clients):
            q.put_nowait(msg)

    def first_message(self):
        return {"state": self.snapshot(), "settings": self.settings.public()}

    def snapshot(self):
        return dict(self.data)

    def update(self, event=None, **changes):
        changed = {k: v for k, v in changes.items() if self.data.get(k) != v}
        self.data.update(changes)
        self.data["updated"] = int(time.time())
        if changed or event:
            msg = {"state": self.snapshot()}
            if event:
                msg["event"] = event
            self.broadcast(msg)


class Twitch:
    """Jetons OAuth (connexion par code) et appels Helix."""

    def __init__(self, http: ClientSession):
        self.http = http
        self.path = DATA_DIR / "tokens.json"
        self.tokens = json.loads(self.path.read_text()) if self.path.exists() else {}
        self.user_id = None
        self.login = None

    def save(self):
        DATA_DIR.mkdir(parents=True, exist_ok=True)
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(json.dumps(self.tokens))
        os.chmod(tmp, 0o600)
        tmp.replace(self.path)

    async def device_login(self):
        async with self.http.post(f"{ID_URL}/device", data={"client_id": CLIENT_ID, "scopes": SCOPES}) as r:
            d = await r.json()
            if r.status != 200:
                raise RuntimeError(f"device: {r.status} {d}")
        interval = d.get("interval", 5)
        deadline = time.time() + d.get("expires_in", 1800)
        log.warning("=" * 60)
        log.warning("Connexion Twitch : va sur %s et saisis le code  %s", d["verification_uri"], d["user_code"])
        log.warning("=" * 60)
        while time.time() < deadline:
            await asyncio.sleep(interval)
            form = {
                "client_id": CLIENT_ID,
                "scopes": SCOPES,
                "device_code": d["device_code"],
                "grant_type": "urn:ietf:params:oauth:grant-type:device_code",
            }
            async with self.http.post(f"{ID_URL}/token", data=form) as r:
                t = await r.json()
            if r.status == 200:
                self.tokens = {"access_token": t["access_token"], "refresh_token": t["refresh_token"]}
                self.save()
                log.info("Compte Twitch connecté.")
                return
            msg = t.get("message", "")
            if "slow_down" in msg:
                interval += 5
            elif "authorization_pending" not in msg:
                raise RuntimeError(f"token: {r.status} {t}")
        raise RuntimeError("code expiré")

    async def refresh(self):
        form = {
            "client_id": CLIENT_ID,
            "grant_type": "refresh_token",
            "refresh_token": self.tokens.get("refresh_token", ""),
        }
        async with self.http.post(f"{ID_URL}/token", data=form) as r:
            t = await r.json()
        if r.status != 200:
            log.warning("Renouvellement du jeton refusé (%s) : nouvelle connexion nécessaire.", t.get("message"))
            self.tokens = {}
            self.save()
            await self.device_login()
            return
        self.tokens = {"access_token": t["access_token"], "refresh_token": t.get("refresh_token", self.tokens["refresh_token"])}
        self.save()

    async def ensure_login(self):
        if not self.tokens.get("access_token"):
            await self.device_login()
        # Twitch demande de valider le jeton au démarrage puis toutes les heures.
        await self.validate()

    async def validate(self):
        headers = {"Authorization": f"OAuth {self.tokens['access_token']}"}
        async with self.http.get(f"{ID_URL}/validate", headers=headers) as r:
            if r.status == 401:
                await self.refresh()
                return await self.validate()
            d = await r.json()
        self.user_id, self.login = d["user_id"], d["login"]
        if d.get("expires_in", 0) < 900:
            await self.refresh()

    async def helix(self, method, path, **kw):
        for attempt in range(2):
            headers = {"Authorization": f"Bearer {self.tokens['access_token']}", "Client-Id": CLIENT_ID}
            async with self.http.request(method, HELIX + path, headers=headers, **kw) as r:
                if r.status == 401 and attempt == 0:
                    await self.refresh()
                    continue
                body = await r.json(content_type=None)
                if r.status >= 400:
                    raise RuntimeError(f"{method} {path}: {r.status} {body}")
                return body


async def poll_followers(tw: Twitch, state: State):
    """Total de followers relu toutes les minutes (rattrape aussi les désabonnements)."""
    last_validate = time.time()
    while True:
        try:
            if time.time() - last_validate > 3000:
                await tw.validate()
                last_validate = time.time()
            d = await tw.helix("GET", f"/channels/followers?broadcaster_id={tw.user_id}&first=1")
            latest = d["data"][0]["user_name"] if d.get("data") else state.data["latest_follower"]
            state.update(login=tw.login, followers=d["total"], latest_follower=latest)
        except Exception as e:  # réseau, API...
            log.warning("Lecture des followers : %s", e)
        await asyncio.sleep(60)


async def eventsub(tw: Twitch, state: State):
    """Follows en temps réel (EventSub par WebSocket, reconnexion automatique)."""
    url, delay = EVENTSUB_WS, 2
    while True:
        try:
            async with tw.http.ws_connect(url, heartbeat=None) as ws:
                url = EVENTSUB_WS
                async for msg in ws:
                    if msg.type != WSMsgType.TEXT:
                        break
                    m = json.loads(msg.data)
                    kind = m["metadata"]["message_type"]
                    if kind == "session_welcome":
                        sid = m["payload"]["session"]["id"]
                        await tw.helix("POST", "/eventsub/subscriptions", json={
                            "type": "channel.follow",
                            "version": "2",
                            "condition": {"broadcaster_user_id": tw.user_id, "moderator_user_id": tw.user_id},
                            "transport": {"method": "websocket", "session_id": sid},
                        })
                        log.info("EventSub : abonné aux follows de %s", tw.login)
                        delay = 2
                    elif kind == "notification":
                        ev = m["payload"]["event"]
                        total = state.data["followers"]
                        try:
                            d = await tw.helix("GET", f"/channels/followers?broadcaster_id={tw.user_id}&first=1")
                            total = d["total"]
                        except Exception as e:
                            log.warning("Total après follow : %s", e)
                            total = (total or 0) + 1
                        log.info("Nouveau follower : %s (total %s)", ev["user_name"], total)
                        state.update(event={"type": "follow", "user": ev["user_name"]},
                                     followers=total, latest_follower=ev["user_name"])
                    elif kind == "session_reconnect":
                        url = m["payload"]["session"]["reconnect_url"]
                        break
                    elif kind == "revocation":
                        log.warning("EventSub révoqué : %s", m["payload"])
        except Exception as e:
            log.warning("EventSub : %s", e)
        await asyncio.sleep(delay)
        delay = min(delay * 2, 60)


async def demo(state: State):
    """Mode démo : faux follows, pour régler l'apparence des overlays."""
    total = 20
    state.update(login="demo", followers=total, latest_follower="Viewer")
    while True:
        await asyncio.sleep(random.uniform(8, 15))
        total += 1
        user = random.choice(["Pikachu_fan", "Tsaef_viewer", "Ronflex", "Évoli42"])
        state.update(event={"type": "follow", "user": user}, followers=total, latest_follower=user)


# --- HTTP -----------------------------------------------------------------------------

def cors(resp):
    resp.headers["Access-Control-Allow-Origin"] = "*"
    resp.headers["Cache-Control"] = "no-store"
    return resp


async def api_state(request):
    return cors(web.json_response(request.app["state"].snapshot()))


async def api_events(request):
    state: State = request.app["state"]
    resp = web.StreamResponse(headers={
        "Content-Type": "text/event-stream",
        "Cache-Control": "no-store",
        "X-Accel-Buffering": "no",  # nginx : pas de mise en tampon
        "Access-Control-Allow-Origin": "*",
    })
    await resp.prepare(request)
    q: asyncio.Queue = asyncio.Queue()
    state.clients.add(q)
    try:
        await resp.write(f"data: {json.dumps(state.first_message())}\n\n".encode())
        while True:
            try:
                msg = await asyncio.wait_for(q.get(), timeout=25)
                await resp.write(f"data: {json.dumps(msg)}\n\n".encode())
            except asyncio.TimeoutError:
                await resp.write(b": ping\n\n")  # garde la connexion ouverte
    except (ConnectionResetError, asyncio.CancelledError):
        pass
    finally:
        state.clients.discard(q)
    return resp


async def index(request):
    return web.FileResponse(PUBLIC_DIR / "index.html")


async def api_settings(request):
    return cors(web.json_response(request.app["state"].settings.public()))


# --- Administration (/admin) -----------------------------------------------------------

def admin_password():
    pw = os.environ.get("ADMIN_PASSWORD")
    if pw:
        return pw
    path = DATA_DIR / "admin.json"
    if path.exists():
        return json.loads(path.read_text())["password"]
    pw = secrets.token_urlsafe(15)
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"password": pw}))
    os.chmod(path, 0o600)
    log.warning("Mot de passe de /admin créé (utilisateur admin) : voir data/admin.json")
    return pw


@web.middleware
async def admin_auth(request, handler):
    if request.path == "/admin" or request.path.startswith("/api/admin/"):
        expected = base64.b64encode(f"admin:{request.app['admin_pw']}".encode()).decode()
        got = request.headers.get("Authorization", "").removeprefix("Basic ").strip()
        if not hmac.compare_digest(got.encode(), expected.encode()):
            await asyncio.sleep(1)  # freine les essais en série
            raise web.HTTPUnauthorized(headers={"WWW-Authenticate": 'Basic realm="stream admin"'})
    return await handler(request)


async def admin_page(request):
    resp = web.FileResponse(Path(__file__).parent / "admin.html")
    resp.headers["Cache-Control"] = "no-store"
    return resp


async def admin_get(request):
    st: State = request.app["state"]
    st.settings.import_titles()
    media = {k: list_media(k) for k in MEDIA_DIRS}
    return web.json_response({"settings": st.settings.data, "media": media, "state": st.snapshot()},
                             headers={"Cache-Control": "no-store"})


def merge_settings(cur, patch, defaults):
    """Applique les champs connus seulement, avec le bon type."""
    for k, v in patch.items():
        if k not in defaults:
            continue
        d = defaults[k]
        if isinstance(d, dict) and k != "videos":
            merge_settings(cur[k], v, d)
        elif k == "videos":
            vids = {}
            for name, meta in (v or {}).items():
                vids[str(name)] = {"title": str(meta.get("title", ""))[:200], "enabled": bool(meta.get("enabled", True))}
            cur[k] = vids
        elif isinstance(d, bool):
            cur[k] = bool(v)
        elif isinstance(d, (int, float)):
            cur[k] = max(0, float(v))
        else:
            cur[k] = str(v)


async def admin_settings(request):
    st: State = request.app["state"]
    try:
        merge_settings(st.settings.data, await request.json(), DEFAULT_SETTINGS)
    except (ValueError, TypeError, AttributeError) as e:
        raise web.HTTPBadRequest(text=str(e))
    st.settings.save()
    st.broadcast({"settings": st.settings.public()})
    return web.json_response({"ok": True})


async def admin_upload(request):
    kind = request.query.get("kind")
    if kind not in MEDIA_DIRS:
        raise web.HTTPBadRequest(text="kind")
    sub, exts = MEDIA_DIRS[kind]
    folder = PUBLIC_DIR / sub
    folder.mkdir(parents=True, exist_ok=True)
    saved = []
    reader = await request.multipart()
    async for part in reader:
        if not part.filename:
            continue
        name = clean_name(part.filename)
        if Path(name).suffix.lower() not in exts:
            raise web.HTTPBadRequest(text=f"type de fichier refusé : {name}")
        tmp = folder / (".upload-" + secrets.token_hex(4))
        try:
            with open(tmp, "wb") as f:
                while chunk := await part.read_chunk(1 << 20):
                    f.write(chunk)
            tmp.replace(folder / name)
        finally:
            tmp.unlink(missing_ok=True)
        saved.append(f"{sub}/{name}")
        log.info("Fichier envoyé : %s/%s", sub, name)
    st: State = request.app["state"]
    st.broadcast({"settings": st.settings.public()})
    return web.json_response({"saved": saved})


async def admin_delete(request):
    d = await request.json()
    kind, path = d.get("kind"), str(d.get("path", ""))
    if kind not in MEDIA_DIRS or path not in {m["path"] for m in list_media(kind)}:
        raise web.HTTPBadRequest(text="fichier inconnu")
    (PUBLIC_DIR / path).unlink(missing_ok=True)
    st: State = request.app["state"]
    st.settings.data["spam"]["videos"].pop(path, None)
    st.settings.save()
    st.broadcast({"settings": st.settings.public()})
    log.info("Fichier supprimé : %s", path)
    return web.json_response({"ok": True})


async def admin_trigger(request):
    d = await request.json()
    st: State = request.app["state"]
    if d.get("type") == "follow":
        st.broadcast({"state": st.snapshot(), "event": {"type": "follow", "user": d.get("user") or "Test_follower", "test": True}})
    elif d.get("type") == "video":
        st.broadcast({"event": {"type": "video", "file": d.get("file")}})
    else:
        raise web.HTTPBadRequest(text="type")
    return web.json_response({"ok": True})


async def start_background(app):
    state: State = app["state"]
    if DEMO:
        app["tasks"] = [asyncio.create_task(demo(state))]
        return
    app["http"] = ClientSession()
    tw = Twitch(app["http"])

    async def run():
        while True:
            try:
                await tw.ensure_login()
                break
            except Exception as e:
                log.warning("Connexion Twitch : %s (nouvel essai dans 30 s)", e)
                await asyncio.sleep(30)
        log.info("Chaîne : %s (id %s)", tw.login, tw.user_id)
        await asyncio.gather(poll_followers(tw, state), eventsub(tw, state))

    app["tasks"] = [asyncio.create_task(run())]


async def stop_background(app):
    for t in app.get("tasks", []):
        t.cancel()
    if "http" in app:
        await app["http"].close()


def make_app():
    app = web.Application(middlewares=[admin_auth], client_max_size=1 << 30)
    app["state"] = State()
    app["admin_pw"] = admin_password()
    app.router.add_get("/api/state", api_state)
    app.router.add_get("/api/settings", api_settings)
    app.router.add_get("/api/events", api_events)
    app.router.add_get("/admin", admin_page)
    app.router.add_get("/api/admin", admin_get)
    app.router.add_post("/api/admin/settings", admin_settings)
    app.router.add_post("/api/admin/upload", admin_upload)
    app.router.add_post("/api/admin/delete", admin_delete)
    app.router.add_post("/api/admin/trigger", admin_trigger)
    app.router.add_get("/", index)
    app.router.add_static("/", PUBLIC_DIR, show_index=False)
    app.on_startup.append(start_background)
    app.on_cleanup.append(stop_background)
    return app


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    # Pas de journal des requêtes : les robots qui scannent tout nouveau
    # sous-domaine le noieraient. On garde les messages utiles (connexion, follows).
    web.run_app(make_app(), host=HOST, port=PORT, access_log=None, print=None)

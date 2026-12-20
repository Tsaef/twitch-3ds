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
"""

import asyncio
import json
import logging
import os
import random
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


class State:
    """Infos publiques de la chaîne, diffusées aux overlays."""

    def __init__(self):
        self.data = {"login": None, "followers": None, "latest_follower": None, "updated": None}
        self.clients: set[asyncio.Queue] = set()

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
            for q in list(self.clients):
                q.put_nowait(msg)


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
        await resp.write(f"data: {json.dumps({'state': state.snapshot()})}\n\n".encode())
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
    app = web.Application()
    app["state"] = State()
    app.router.add_get("/api/state", api_state)
    app.router.add_get("/api/events", api_events)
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

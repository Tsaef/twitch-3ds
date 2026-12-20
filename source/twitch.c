#include "twitch.h"

#include <3ds.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "http.h"
#include "json.h"

// Appli « publique » déclarée sur dev.twitch.tv : pas de secret, l'identifiant
// peut être embarqué.
#define CLIENT_ID "d25wmpqe3n1dxx0vmw9s51st7c2yhn"
#define SCOPES                                                                                      \
	"channel:manage:broadcast moderator:manage:chat_settings moderator:manage:shield_mode "     \
	"channel:manage:polls channel:manage:raids clips:edit channel:edit:commercial chat:read " \
	"chat:edit moderator:manage:banned_users moderator:manage:chat_messages"
// À incrémenter quand SCOPES change : les sessions plus anciennes doivent se reconnecter.
#define SCOPES_VERSION 2
#define HELIX "https://api.twitch.tv/helix"

static Thread worker;
static volatile bool quit = false;
static LightLock lock;

static volatile TwitchState state = TW_LOGGED_OUT;
static volatile bool busy = false;
static char user_code[32];
static char device_code[128];
static u64 device_expires = 0, device_next_poll = 0;
static int device_interval = 5;
static ChatModes modes;
static u64 modes_next_refresh = 0;
static bool stream_live = false;  // état du live d'après l'API (rafraîchi toutes les 30 s)
static long stream_viewers = 0;
static char message[160];
static bool just_logged_in = false;

// Résultats de recherche de catégorie
#define CAT_MAX 5
static char cat_ids[CAT_MAX][32], cat_names[CAT_MAX][96];
static int cat_count = 0;
static bool cat_ready = false;

// Action demandée par l'interface (une à la fois)
static volatile int pending = -1;
static char arg[3][160];

static void set_message(const char *fmt, ...)
{
	char buf[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	LightLock_Lock(&lock);
	snprintf(message, sizeof message, "%s", buf);
	LightLock_Unlock(&lock);
}

// --- Jetons -----------------------------------------------------------------------------

static bool store_tokens(const char *json)
{
	char at[64], rt[128];
	if (!json_str(json, "access_token", at, sizeof at) || !at[0])
		return false;
	json_str(json, "refresh_token", rt, sizeof rt);
	LightLock_Lock(&lock);
	snprintf(g_config.access_token, sizeof g_config.access_token, "%s", at);
	if (rt[0])
		snprintf(g_config.refresh_token, sizeof g_config.refresh_token, "%s", rt);
	LightLock_Unlock(&lock);
	config_save();
	return true;
}

static bool refresh_tokens(void)
{
	if (!g_config.refresh_token[0])
		return false;
	char rt[256], body[512];
	url_encode(g_config.refresh_token, rt, sizeof rt);
	snprintf(body, sizeof body, "client_id=%s&grant_type=refresh_token&refresh_token=%s", CLIENT_ID, rt);
	const char *h[] = { "Content-Type: application/x-www-form-urlencoded", NULL };
	HttpResponse r;
	http_request("POST", "https://id.twitch.tv/oauth2/token", h, body, &r);
	bool ok = r.status == 200 && store_tokens(r.body);
	http_free(&r);
	return ok;
}

static void logout(void)
{
	LightLock_Lock(&lock);
	g_config.access_token[0] = g_config.refresh_token[0] = 0;
	g_config.user_id[0] = g_config.login[0] = 0;
	modes.known = false;
	LightLock_Unlock(&lock);
	config_save();
	state = TW_LOGGED_OUT;
}

// Requête Helix authentifiée ; renouvelle le jeton une fois s'il a expiré.
static void helix(const char *method, const char *path, const char *json_body, HttpResponse *r)
{
	char url[512];
	snprintf(url, sizeof url, HELIX "%s", path);
	for (int attempt = 0; attempt < 2; attempt++) {
		char auth[96], cid[64];
		snprintf(auth, sizeof auth, "Authorization: Bearer %s", g_config.access_token);
		snprintf(cid, sizeof cid, "Client-Id: %s", CLIENT_ID);
		const char *h[] = { auth, cid, "Content-Type: application/json", NULL };
		http_request(method, url, h, json_body, r);
		if (r->status != 401 || attempt == 1)
			return;
		http_free(r);
		if (!refresh_tokens()) {
			logout();
			set_message("Session Twitch expirée : reconnecte-toi.");
			r->status = 401;
			r->body = calloc(1, 1);
			return;
		}
	}
}

// Message d'erreur lisible pour une réponse Helix en échec.
static void report_error(const char *what, HttpResponse *r)
{
	char msg[128] = "";
	json_str(r->body, "message", msg, sizeof msg);
	if (r->status == 0)
		set_message("%s : réseau (%s)", what, r->error);
	else
		set_message("%s : erreur %ld %s", what, r->status, msg);
}

// --- Connexion par code (Device Code Flow) -------------------------------------------

static void start_device_flow(void)
{
	char scopes[512], body[700];
	url_encode(SCOPES, scopes, sizeof scopes);
	snprintf(body, sizeof body, "client_id=%s&scopes=%s", CLIENT_ID, scopes);
	const char *h[] = { "Content-Type: application/x-www-form-urlencoded", NULL };
	HttpResponse r;
	http_request("POST", "https://id.twitch.tv/oauth2/device", h, body, &r);
	long interval = 5, expires = 1800;
	if (r.status == 200 && json_str(r.body, "device_code", device_code, sizeof device_code)) {
		LightLock_Lock(&lock);
		json_str(r.body, "user_code", user_code, sizeof user_code);
		LightLock_Unlock(&lock);
		json_int(r.body, "interval", &interval);
		json_int(r.body, "expires_in", &expires);
		device_interval = interval > 0 ? interval : 5;
		device_expires = osGetTime() + expires * 1000;
		device_next_poll = osGetTime() + device_interval * 1000;
		state = TW_WAIT_CODE;
	} else {
		report_error("Connexion", &r);
		state = TW_LOGGED_OUT;
	}
	http_free(&r);
}

static bool fetch_user(void)
{
	HttpResponse r;
	helix("GET", "/users", NULL, &r);
	bool ok = false;
	if (r.status == 200) {
		LightLock_Lock(&lock);
		ok = json_str(r.body, "id", g_config.user_id, sizeof g_config.user_id) &&
		     json_str(r.body, "login", g_config.login, sizeof g_config.login);
		LightLock_Unlock(&lock);
		config_save();
	}
	http_free(&r);
	return ok;
}

static void poll_device(void)
{
	if (osGetTime() < device_next_poll)
		return;
	if (osGetTime() > device_expires) {
		state = TW_LOGGED_OUT;
		set_message("Code expiré : touche « Connexion » pour recommencer.");
		return;
	}
	char scopes[512], dc[256], body[1000];
	url_encode(SCOPES, scopes, sizeof scopes);
	url_encode(device_code, dc, sizeof dc);
	snprintf(body, sizeof body,
	         "client_id=%s&scopes=%s&device_code=%s&grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Adevice_code",
	         CLIENT_ID, scopes, dc);
	const char *h[] = { "Content-Type: application/x-www-form-urlencoded", NULL };
	HttpResponse r;
	http_request("POST", "https://id.twitch.tv/oauth2/token", h, body, &r);
	if (r.status == 200 && store_tokens(r.body)) {
		g_config.scopes_v = SCOPES_VERSION;
		if (fetch_user()) {
			state = TW_LOGGED_IN;
			modes_next_refresh = 0;
			LightLock_Lock(&lock);
			just_logged_in = true;
			LightLock_Unlock(&lock);
			set_message("Connecté en tant que %s.", g_config.login);
		} else {
			logout();
			set_message("Connexion : impossible de lire le compte.");
		}
	} else if (r.status == 400 && strstr(r.body, "authorization_pending")) {
		// l'utilisateur n'a pas encore saisi le code
	} else if (r.status == 400 && strstr(r.body, "slow_down")) {
		device_interval += 5;
	} else if (r.status != 0) {
		report_error("Connexion", &r);
		state = TW_LOGGED_OUT;
	}
	http_free(&r);
	device_next_poll = osGetTime() + device_interval * 1000;
}

// --- État des modes du chat ------------------------------------------------------------

static void refresh_modes(void)
{
	char path[160];
	HttpResponse r;
	ChatModes m = { 0 };
	snprintf(path, sizeof path, "/chat/settings?broadcaster_id=%s&moderator_id=%s", g_config.user_id,
	         g_config.user_id);
	helix("GET", path, NULL, &r);
	bool ok = r.status == 200;
	if (ok) {
		json_bool(r.body, "emote_mode", &m.emote);
		json_bool(r.body, "follower_mode", &m.followers);
		json_bool(r.body, "subscriber_mode", &m.subs);
		json_bool(r.body, "slow_mode", &m.slow);
	}
	http_free(&r);
	if (state != TW_LOGGED_IN)
		return;
	snprintf(path, sizeof path, "/moderation/shield_mode?broadcaster_id=%s&moderator_id=%s",
	         g_config.user_id, g_config.user_id);
	helix("GET", path, NULL, &r);
	if (r.status == 200)
		json_bool(r.body, "is_active", &m.shield);
	http_free(&r);
	m.known = ok;
	LightLock_Lock(&lock);
	modes = m;
	LightLock_Unlock(&lock);
	modes_next_refresh = osGetTime() + 30000;

	// Live en cours et nombre de spectateurs (data vide quand on n'est pas en live)
	snprintf(path, sizeof path, "/streams?user_id=%s", g_config.user_id);
	helix("GET", path, NULL, &r);
	if (r.status == 200) {
		long v = 0;
		bool live = json_int(r.body, "viewer_count", &v);
		LightLock_Lock(&lock);
		stream_live = live;
		stream_viewers = v;
		LightLock_Unlock(&lock);
	}
	http_free(&r);
}

// --- Actions ------------------------------------------------------------------------------

static void set_chat_setting(const char *what, const char *json)
{
	char path[160];
	snprintf(path, sizeof path, "/chat/settings?broadcaster_id=%s&moderator_id=%s", g_config.user_id,
	         g_config.user_id);
	HttpResponse r;
	helix("PATCH", path, json, &r);
	if (r.status == 200)
		set_message("%s", what);
	else
		report_error("Paramètres du chat", &r);
	http_free(&r);
	refresh_modes();
}

// Identifiant d'une chaîne à partir de son nom.
static bool user_id_of(const char *login, char *out, size_t outsz)
{
	char enc[128], path[192];
	url_encode(login, enc, sizeof enc);
	snprintf(path, sizeof path, "/users?login=%s", enc);
	HttpResponse r;
	helix("GET", path, NULL, &r);
	bool ok = r.status == 200 && json_str(r.body, "id", out, outsz);
	http_free(&r);
	return ok;
}

static void run_action(int a)
{
	char path[256], body[1024], e1[320], e2[320], e3[320];
	HttpResponse r;
	ChatModes m = twitch_modes();
	const char *id = g_config.user_id;

	switch (a) {
	case ACT_EMOTE:
		set_chat_setting(m.emote ? "Mode émoticônes désactivé" : "Mode émoticônes activé",
		                 m.emote ? "{\"emote_mode\":false}" : "{\"emote_mode\":true}");
		return;
	case ACT_FOLLOWERS:
		set_chat_setting(m.followers ? "Chat ouvert à tous" : "Chat réservé aux followers",
		                 m.followers ? "{\"follower_mode\":false}"
		                             : "{\"follower_mode\":true,\"follower_mode_duration\":0}");
		return;
	case ACT_SUBS:
		set_chat_setting(m.subs ? "Chat ouvert à tous" : "Chat réservé aux abonnés",
		                 m.subs ? "{\"subscriber_mode\":false}" : "{\"subscriber_mode\":true}");
		return;
	case ACT_SLOW:
		set_chat_setting(m.slow ? "Mode lent désactivé" : "Mode lent activé (30 s)",
		                 m.slow ? "{\"slow_mode\":false}"
		                        : "{\"slow_mode\":true,\"slow_mode_wait_time\":30}");
		return;
	case ACT_SHIELD:
		snprintf(path, sizeof path, "/moderation/shield_mode?broadcaster_id=%s&moderator_id=%s", id, id);
		helix("PUT", path, m.shield ? "{\"is_active\":false}" : "{\"is_active\":true}", &r);
		if (r.status == 200)
			set_message(m.shield ? "Mode bouclier désactivé" : "Mode bouclier activé");
		else
			report_error("Mode bouclier", &r);
		http_free(&r);
		refresh_modes();
		return;
	case ACT_MARKER:
		snprintf(body, sizeof body, "{\"user_id\":\"%s\",\"description\":\"Twitch 3DS\"}", id);
		helix("POST", "/streams/markers", body, &r);
		if (r.status == 200)
			set_message("Marqueur ajouté");
		else if (r.status == 404)
			set_message("Marqueur : tu n'es pas en live");
		else
			report_error("Marqueur", &r);
		http_free(&r);
		return;
	case ACT_CLIP:
		snprintf(path, sizeof path, "/clips?broadcaster_id=%s", id);
		helix("POST", path, NULL, &r);
		if (r.status == 202) {
			char clip[32] = "";
			json_str(r.body, "id", clip, sizeof clip);
			set_message("Clip créé : %s", clip);
		} else if (r.status == 404) {
			set_message("Clip : tu n'es pas en live");
		} else {
			report_error("Clip", &r);
		}
		http_free(&r);
		return;
	case ACT_AD:
		snprintf(body, sizeof body, "{\"broadcaster_id\":\"%s\",\"length\":30}", id);
		helix("POST", "/channels/commercial", body, &r);
		if (r.status == 200)
			set_message("Publicité de 30 s lancée");
		else
			report_error("Publicité", &r);
		http_free(&r);
		return;
	case ACT_RAID: {
		char target[32];
		if (!user_id_of(arg[0], target, sizeof target)) {
			set_message("Raid : chaîne « %s » introuvable", arg[0]);
			return;
		}
		snprintf(path, sizeof path, "/raids?from_broadcaster_id=%s&to_broadcaster_id=%s", id, target);
		helix("POST", path, NULL, &r);
		if (r.status == 200)
			set_message("Raid vers %s en préparation (lance-le sur Twitch)", arg[0]);
		else
			report_error("Raid", &r);
		http_free(&r);
		return;
	}
	case ACT_POLL:
		json_escape(arg[0], e1, sizeof e1);
		json_escape(arg[1], e2, sizeof e2);
		json_escape(arg[2], e3, sizeof e3);
		snprintf(body, sizeof body,
		         "{\"broadcaster_id\":\"%s\",\"title\":\"%s\",\"choices\":[{\"title\":\"%s\"},"
		         "{\"title\":\"%s\"}],\"duration\":120}",
		         id, e1, e2, e3);
		helix("POST", "/polls", body, &r);
		if (r.status == 200)
			set_message("Sondage lancé (2 min)");
		else
			report_error("Sondage", &r);
		http_free(&r);
		return;
	case ACT_SEARCH_CATEGORY: {
		// Jusqu'à 5 catégories : l'utilisateur choisit sur l'écran du bas.
		char enc[256];
		url_encode(arg[0], enc, sizeof enc);
		snprintf(path, sizeof path, "/search/categories?query=%s&first=%d", enc, CAT_MAX);
		helix("GET", path, NULL, &r);
		int n = 0;
		char ids[CAT_MAX][32], names[CAT_MAX][96];
		if (r.status == 200) {
			// Chaque catégorie est un objet {...} sans imbrication dans "data":[...]
			const char *p = strstr(r.body, "\"data\"");
			while (p && n < CAT_MAX && (p = strchr(p, '{'))) {
				const char *end = strchr(p, '}');
				if (!end)
					break;
				char obj[512];
				size_t len = end - p + 1 < sizeof obj ? (size_t)(end - p + 1) : sizeof obj - 1;
				memcpy(obj, p, len);
				obj[len] = 0;
				if (json_str(obj, "id", ids[n], sizeof ids[n]) && json_str(obj, "name", names[n], sizeof names[n]))
					n++;
				p = end + 1;
			}
		} else {
			report_error("Recherche de catégorie", &r);
		}
		http_free(&r);
		if (r.status == 200 && n == 0)
			set_message("Aucune catégorie pour « %s »", arg[0]);
		LightLock_Lock(&lock);
		memcpy(cat_ids, ids, sizeof ids);
		memcpy(cat_names, names, sizeof names);
		cat_count = n;
		cat_ready = n > 0;
		LightLock_Unlock(&lock);
		return;
	}
	case ACT_EDIT_INFO: {
		// arg1 = titre (vide = inchangé), arg2 = id de catégorie, arg3 = nom de la catégorie
		json_escape(arg[0], e1, sizeof e1);
		int n = snprintf(body, sizeof body, "{");
		if (arg[0][0])
			n += snprintf(body + n, sizeof body - n, "\"title\":\"%s\"%s", e1, arg[1][0] ? "," : "");
		if (arg[1][0])
			n += snprintf(body + n, sizeof body - n, "\"game_id\":\"%s\"", arg[1]);
		snprintf(body + n, sizeof body - n, "}");
		snprintf(path, sizeof path, "/channels?broadcaster_id=%s", id);
		helix("PATCH", path, body, &r);
		if (r.status == 204) {
			if (arg[1][0])
				set_message("Catégorie : %s%s", arg[2], arg[0][0] ? " (titre mis à jour)" : "");
			else
				set_message("Titre mis à jour");
		} else {
			report_error("Infos du stream", &r);
		}
		http_free(&r);
		return;
	}
	case ACT_MOD_DELETE:
		snprintf(path, sizeof path, "/moderation/chat?broadcaster_id=%s&moderator_id=%s&message_id=%s",
		         arg[2], id, arg[0]);
		helix("DELETE", path, NULL, &r);
		if (r.status == 204)
			set_message("Message supprimé");
		else
			report_error("Suppression", &r);
		http_free(&r);
		return;
	case ACT_MOD_TIMEOUT:
	case ACT_MOD_BAN:
		snprintf(path, sizeof path, "/moderation/bans?broadcaster_id=%s&moderator_id=%s", arg[2], id);
		if (a == ACT_MOD_TIMEOUT)
			snprintf(body, sizeof body,
			         "{\"data\":{\"user_id\":\"%s\",\"duration\":%s,\"reason\":\"Twitch 3DS\"}}", arg[0],
			         arg[1]);
		else
			snprintf(body, sizeof body, "{\"data\":{\"user_id\":\"%s\",\"reason\":\"Twitch 3DS\"}}",
			         arg[0]);
		helix("POST", path, body, &r);
		if (r.status == 200)
			set_message(a == ACT_MOD_BAN ? "Utilisateur banni" : "Timeout appliqué");
		else
			report_error(a == ACT_MOD_BAN ? "Ban" : "Timeout", &r);
		http_free(&r);
		return;
	case ACT_MOD_UNBAN:
		snprintf(path, sizeof path, "/moderation/bans?broadcaster_id=%s&moderator_id=%s&user_id=%s", arg[2],
		         id, arg[0]);
		helix("DELETE", path, NULL, &r);
		if (r.status == 204)
			set_message("Utilisateur débanni");
		else
			report_error("Débannissement", &r);
		http_free(&r);
		return;
	default:
		return;
	}
}

// --- Fil de travail -------------------------------------------------------------------------

static void worker_main(void *unused)
{
	(void)unused;
	if (g_config.access_token[0]) {
		state = TW_CHECKING;
		if (fetch_user()) {
			state = TW_LOGGED_IN;
		} else if (g_config.access_token[0]) {
			// Réseau indisponible au démarrage : on garde la session, on réessaiera.
			state = TW_LOGGED_IN;
		} else {
			state = TW_LOGGED_OUT;
		}
	}
	while (!quit) {
		int a = pending;
		if (a >= 0) {
			busy = true;
			if (a == ACT_LOGIN) {
				if (state == TW_LOGGED_IN) {
					logout();
					set_message("Déconnecté de Twitch.");
				} else {
					start_device_flow();
				}
			} else if (state == TW_LOGGED_IN) {
				run_action(a);
			}
			pending = -1;
			busy = false;
		}
		if (state == TW_WAIT_CODE) {
			busy = true;
			poll_device();
			busy = false;
		}
		if (state == TW_LOGGED_IN && osGetTime() >= modes_next_refresh) {
			busy = true;
			refresh_modes();
			busy = false;
		}
		svcSleepThread(100 * 1000 * 1000LL);
	}
}

void twitch_init(void)
{
	LightLock_Init(&lock);
	http_global_init();
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	worker = threadCreate(worker_main, NULL, 256 * 1024, prio + 1, -2, false);
}

void twitch_exit(void)
{
	quit = true;
	if (worker) {
		threadJoin(worker, 30ULL * 1000 * 1000 * 1000);
		threadFree(worker);
	}
}

TwitchState twitch_state(void) { return state; }
bool twitch_busy(void) { return busy || pending >= 0; }
bool twitch_can_moderate(void) { return state == TW_LOGGED_IN && g_config.scopes_v >= SCOPES_VERSION; }

void twitch_user_code(char *out, int outsz)
{
	LightLock_Lock(&lock);
	snprintf(out, outsz, "%s", user_code);
	LightLock_Unlock(&lock);
}

void twitch_login_name(char *out, int outsz)
{
	LightLock_Lock(&lock);
	snprintf(out, outsz, "%s", g_config.login);
	LightLock_Unlock(&lock);
}

ChatModes twitch_modes(void)
{
	LightLock_Lock(&lock);
	ChatModes m = modes;
	LightLock_Unlock(&lock);
	return m;
}

bool twitch_action(TwitchAction a, const char *a1, const char *a2, const char *a3)
{
	if (pending >= 0 || busy)
		return false;
	snprintf(arg[0], sizeof arg[0], "%s", a1 ? a1 : "");
	snprintf(arg[1], sizeof arg[1], "%s", a2 ? a2 : "");
	snprintf(arg[2], sizeof arg[2], "%s", a3 ? a3 : "");
	pending = a;
	return true;
}

bool twitch_take_message(char *out, int outsz)
{
	LightLock_Lock(&lock);
	bool has = message[0] != 0;
	if (has) {
		snprintf(out, outsz, "%s", message);
		message[0] = 0;
	}
	LightLock_Unlock(&lock);
	return has;
}

bool twitch_take_just_logged_in(void)
{
	LightLock_Lock(&lock);
	bool v = just_logged_in;
	just_logged_in = false;
	LightLock_Unlock(&lock);
	return v;
}

int twitch_take_categories(char ids[][32], char names[][96], int max)
{
	LightLock_Lock(&lock);
	int n = 0;
	if (cat_ready) {
		n = cat_count < max ? cat_count : max;
		memcpy(ids, cat_ids, sizeof cat_ids[0] * n);
		memcpy(names, cat_names, sizeof cat_names[0] * n);
		cat_ready = false;
	}
	LightLock_Unlock(&lock);
	return n;
}

bool twitch_stream(int *viewers)
{
	LightLock_Lock(&lock);
	bool live = state == TW_LOGGED_IN && stream_live;
	if (viewers)
		*viewers = (int)stream_viewers;
	LightLock_Unlock(&lock);
	return live;
}

#include "overlay.h"

#include <3ds.h>
#include <mbedtls/base64.h>
#include <stdio.h>
#include <string.h>

#include "config.h"
#include "http.h"
#include "json.h"

static Thread worker;
static LightLock lock;
static volatile bool quit;
static volatile int pending = -1;
static volatile bool restart;
static volatile OverlayState state = OV_OFF;
static volatile bool spam_enabled = true;
static char message[96];

static void set_message(const char *m)
{
	LightLock_Lock(&lock);
	snprintf(message, sizeof message, "%s", m);
	LightLock_Unlock(&lock);
}

static void base_url(char *out, size_t n)
{
	snprintf(out, n, "%s", g_config.overlay_url[0] ? g_config.overlay_url : "https://stream.tsaef.fr");
	size_t l = strlen(out);
	while (l && out[l - 1] == '/')
		out[--l] = 0;
}

// Lit l'état public (sans mot de passe) : vidéos aléatoires actives ou non.
static void refresh(void)
{
	char url[192];
	base_url(url, sizeof url - 16);
	strcat(url, "/api/settings");
	HttpResponse r;
	http_request("GET", url, NULL, NULL, &r);
	// "spam" vient après "follow", qui n'a pas de clé "enabled"
	const char *spam = r.status == 200 ? strstr(r.body, "\"spam\"") : NULL;
	bool en;
	if (spam && json_bool(spam, "enabled", &en)) {
		spam_enabled = en;
		state = OV_OK;
	} else {
		state = OV_ERROR;
	}
	http_free(&r);
}

static void post_admin(const char *path, const char *body, const char *ok_msg)
{
	char url[192], auth[256], cred[192], hdr[300];
	size_t olen = 0;
	base_url(url, sizeof url - 32);
	strcat(url, path);
	snprintf(cred, sizeof cred, "admin:%s", g_config.overlay_password);
	mbedtls_base64_encode((unsigned char *)auth, sizeof auth, &olen, (const unsigned char *)cred, strlen(cred));
	snprintf(hdr, sizeof hdr, "Authorization: Basic %s", auth);
	const char *headers[] = { hdr, "Content-Type: application/json", NULL };
	HttpResponse r;
	http_request("POST", url, headers, body, &r);
	if (r.status == 200)
		set_message(ok_msg);
	else if (r.status == 401)
		set_message("Mot de passe du serveur refusé (Réglages)");
	else if (r.status)
		set_message("Le serveur a refusé la commande");
	else
		set_message("Serveur d'overlays injoignable");
	http_free(&r);
}

static void worker_main(void *unused)
{
	(void)unused;
	u64 next_refresh = 0;
	while (!quit) {
		if (restart) {
			restart = false;
			next_refresh = 0;
		}
		if (!g_config.overlay_password[0]) {
			state = OV_OFF;
		} else {
			int a = pending;
			if (a >= 0) {
				switch (a) {
				case OVA_SPAM_TOGGLE: {
					bool want = !spam_enabled;
					post_admin("/api/admin/settings", want ? "{\"spam\":{\"enabled\":true}}" : "{\"spam\":{\"enabled\":false}}",
					           want ? "Vidéos aléatoires activées" : "Vidéos aléatoires en pause");
					break;
				}
				case OVA_RANDOM_VIDEO:
					post_admin("/api/admin/trigger", "{\"type\":\"video\"}", "Vidéo lancée");
					break;
				case OVA_TEST_FOLLOW:
					post_admin("/api/admin/trigger", "{\"type\":\"follow\"}", "Alerte de test envoyée");
					break;
				}
				pending = -1;
				next_refresh = 0;
			}
			if (osGetTime() >= next_refresh) {
				refresh();
				next_refresh = osGetTime() + 20000;
			}
		}
		svcSleepThread(100 * 1000 * 1000LL);
	}
}

void overlay_init(void)
{
	LightLock_Init(&lock);
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	worker = threadCreate(worker_main, NULL, 256 * 1024, prio + 1, -2, false);
}

void overlay_exit(void)
{
	quit = true;
	if (worker) {
		threadJoin(worker, 30ULL * 1000 * 1000 * 1000);
		threadFree(worker);
	}
}

void overlay_restart(void)
{
	state = g_config.overlay_password[0] ? OV_UNKNOWN : OV_OFF;
	restart = true;
}

OverlayState overlay_state(void) { return state; }
bool overlay_spam_enabled(void) { return spam_enabled; }

bool overlay_action(OverlayAction a)
{
	if (pending >= 0)
		return false;
	pending = a;
	return true;
}

bool overlay_take_message(char *out, int outsz)
{
	LightLock_Lock(&lock);
	bool has = message[0] != 0;
	snprintf(out, outsz, "%s", message);
	message[0] = 0;
	LightLock_Unlock(&lock);
	return has;
}

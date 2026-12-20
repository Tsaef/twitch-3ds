#include "obs.h"

#include <3ds.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "config.h"
#include "json.h"

#define RX_MAX (128 * 1024)

static ObsInfo info = { .state = OBS_OFF, .status = "OBS : non configuré" };
static int sock = -1;
static u8 *rx;            // octets reçus pas encore traités
static size_t rx_len = 0;
static char *msg;         // message WebSocket en cours de réassemblage
static size_t msg_len = 0;
static bool upgraded = false;  // réponse HTTP 101 reçue
static u64 retry_at = 0, connect_started = 0;
static int retry_delay = 2;

const ObsInfo *obs_info(void) { return &info; }

static void set_status(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(info.status, sizeof info.status, fmt, ap);
	va_end(ap);
	fprintf(stderr, "[obs] %s\n", info.status);  // journal (tools/3ds-test.py)
}

static void close_sock(void)
{
	if (sock >= 0)
		close(sock);
	sock = -1;
	rx_len = msg_len = 0;
	upgraded = false;
}

static void schedule_retry(const char *why)
{
	close_sock();
	info.state = OBS_WAIT_RETRY;
	set_status("OBS : %s (nouvel essai dans %d s)", why, retry_delay);
	retry_at = osGetTime() + retry_delay * 1000;
	if (retry_delay < 30)
		retry_delay *= 2;
}

// --- WebSocket (client : trames masquées) ---------------------------------------------

static bool send_all(const void *buf, size_t len)
{
	const u8 *p = buf;
	u64 deadline = osGetTime() + 2000;
	while (len > 0) {
		ssize_t n = send(sock, p, len, 0);
		if (n > 0) {
			p += n;
			len -= n;
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && osGetTime() < deadline) {
			svcSleepThread(1000000);
		} else {
			return false;
		}
	}
	return true;
}

static void ws_send(int opcode, const char *data, size_t len)
{
	if (sock < 0)
		return;
	u8 head[14];
	size_t h = 0;
	head[h++] = 0x80 | opcode;
	if (len < 126) {
		head[h++] = 0x80 | len;
	} else if (len < 65536) {
		head[h++] = 0x80 | 126;
		head[h++] = len >> 8;
		head[h++] = len;
	} else {
		head[h++] = 0x80 | 127;
		for (int i = 7; i >= 0; i--)
			head[h++] = i < 4 ? (u8)(len >> (i * 8)) : 0;
	}
	u8 mask[4];
	u32 r = rand();
	memcpy(mask, &r, 4);
	memcpy(head + h, mask, 4);
	h += 4;
	u8 *frame = malloc(h + len);
	if (!frame)
		return;
	memcpy(frame, head, h);
	for (size_t i = 0; i < len; i++)
		frame[h + i] = data[i] ^ mask[i & 3];
	if (!send_all(frame, h + len))
		schedule_retry("connexion perdue");
	free(frame);
}

static void ws_send_json(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	if (n > 0 && n < (int)sizeof buf)
		ws_send(1, buf, n);
}

static void request(const char *type, const char *id, const char *data_json)
{
	if (data_json)
		ws_send_json("{\"op\":6,\"d\":{\"requestType\":\"%s\",\"requestId\":\"%s\",\"requestData\":%s}}", type, id,
		             data_json);
	else
		ws_send_json("{\"op\":6,\"d\":{\"requestType\":\"%s\",\"requestId\":\"%s\"}}", type, id);
}

// --- Protocole obs-websocket v5 ---------------------------------------------------------

// base64(sha256(a + b))
static void sha256_b64(const char *a, const char *b, char *out, size_t outsz)
{
	size_t la = strlen(a), lb = strlen(b);
	char *cat = malloc(la + lb + 1);
	if (!cat) {
		out[0] = 0;
		return;
	}
	memcpy(cat, a, la);
	memcpy(cat + la, b, lb + 1);
	unsigned char hash[32];
#if MBEDTLS_VERSION_MAJOR < 3
	mbedtls_sha256_ret((const unsigned char *)cat, la + lb, hash, 0);
#else
	mbedtls_sha256((const unsigned char *)cat, la + lb, hash, 0);
#endif
	free(cat);
	size_t olen = 0;
	mbedtls_base64_encode((unsigned char *)out, outsz, &olen, hash, sizeof hash);
	out[olen] = 0;
}

static void on_hello(const char *m)
{
	char challenge[128], salt[128];
	// 1 (General) + 4 (Scenes) + 8 (Inputs) + 64 (Outputs)
	const int events = 1 | 4 | 8 | 64;
	if (json_str(m, "challenge", challenge, sizeof challenge) && json_str(m, "salt", salt, sizeof salt)) {
		if (!g_config.obs_password[0]) {
			info.state = OBS_OFF;
			close_sock();
			set_status("OBS demande un mot de passe (tuile Réglages)");
			return;
		}
		char secret[64], auth[64];
		sha256_b64(g_config.obs_password, salt, secret, sizeof secret);
		sha256_b64(secret, challenge, auth, sizeof auth);
		ws_send_json("{\"op\":1,\"d\":{\"rpcVersion\":1,\"authentication\":\"%s\",\"eventSubscriptions\":%d}}", auth,
		             events);
	} else {
		ws_send_json("{\"op\":1,\"d\":{\"rpcVersion\":1,\"eventSubscriptions\":%d}}", events);
	}
	set_status("OBS : identification...");
}

static void ask_everything(void)
{
	request("GetSceneList", "scenes", NULL);
	request("GetStreamStatus", "stream", NULL);
	request("GetRecordStatus", "record", NULL);
	request("GetSpecialInputs", "special", NULL);
}

static void parse_scenes(const char *m)
{
	// "scenes":[{"sceneIndex":0,"sceneName":"..."}, ...] : du bas vers le haut d'OBS.
	char names[OBS_MAX_SCENES][64];
	int n = 0;
	const char *p = strstr(m, "\"scenes\"");
	while (p && n < OBS_MAX_SCENES && (p = strstr(p, "\"sceneName\""))) {
		json_str(p, "sceneName", names[n], sizeof names[n]);
		n++;
		p += 11;
	}
	info.scene_count = n;
	for (int i = 0; i < n; i++)
		snprintf(info.scenes[i], sizeof info.scenes[i], "%s", names[n - 1 - i]);
	json_str(m, "currentProgramSceneName", info.current_scene, sizeof info.current_scene);
}

static void ask_mute(const char *name, const char *id)
{
	char esc[160], data[200];
	json_escape(name, esc, sizeof esc);
	snprintf(data, sizeof data, "{\"inputName\":\"%s\"}", esc);
	request("GetInputMute", id, data);
}

static void on_response(const char *m)
{
	char id[32];
	json_str(m, "requestId", id, sizeof id);
	bool ok = true;
	json_bool(m, "result", &ok);
	if (!ok) {
		char comment[96] = "";
		json_str(m, "comment", comment, sizeof comment);
		set_status("OBS : %s", comment[0] ? comment : "requête refusée");
		return;
	}
	if (!strcmp(id, "scenes")) {
		parse_scenes(m);
	} else if (!strcmp(id, "stream")) {
		json_bool(m, "outputActive", &info.streaming);
	} else if (!strcmp(id, "record")) {
		json_bool(m, "outputActive", &info.recording);
	} else if (!strcmp(id, "special")) {
		info.has_mic = json_str(m, "mic1", info.mic_name, sizeof info.mic_name) && info.mic_name[0];
		info.has_desktop = json_str(m, "desktop1", info.desktop_name, sizeof info.desktop_name) &&
		                   info.desktop_name[0];
		if (info.has_mic)
			ask_mute(info.mic_name, "mute_mic");
		if (info.has_desktop)
			ask_mute(info.desktop_name, "mute_desktop");
	} else if (!strcmp(id, "mute_mic")) {
		json_bool(m, "inputMuted", &info.mic_muted);
	} else if (!strcmp(id, "mute_desktop")) {
		json_bool(m, "inputMuted", &info.desktop_muted);
	}
}

static void on_event(const char *m)
{
	char type[64];
	json_str(m, "eventType", type, sizeof type);
	if (!strcmp(type, "CurrentProgramSceneChanged")) {
		json_str(m, "sceneName", info.current_scene, sizeof info.current_scene);
	} else if (!strcmp(type, "SceneListChanged") || !strcmp(type, "SceneNameChanged") ||
	           !strcmp(type, "SceneCreated") || !strcmp(type, "SceneRemoved")) {
		request("GetSceneList", "scenes", NULL);
	} else if (!strcmp(type, "StreamStateChanged")) {
		json_bool(m, "outputActive", &info.streaming);
	} else if (!strcmp(type, "RecordStateChanged")) {
		json_bool(m, "outputActive", &info.recording);
	} else if (!strcmp(type, "InputMuteStateChanged")) {
		char name[64];
		bool muted = false;
		json_str(m, "inputName", name, sizeof name);
		json_bool(m, "inputMuted", &muted);
		if (info.has_mic && !strcmp(name, info.mic_name))
			info.mic_muted = muted;
		if (info.has_desktop && !strcmp(name, info.desktop_name))
			info.desktop_muted = muted;
	} else if (!strcmp(type, "ExitStarted")) {
		schedule_retry("OBS fermé");
	}
}

static void on_message(const char *m)
{
	long op = -1;
	json_int(m, "op", &op);
	switch (op) {
	case 0: // Hello
		on_hello(m);
		break;
	case 2: // Identified
		info.state = OBS_READY;
		retry_delay = 2;
		set_status("OBS connecté (%s)", g_config.obs_host);
		ask_everything();
		break;
	case 5: // Event
		on_event(m);
		break;
	case 7: // RequestResponse
		on_response(m);
		break;
	}
}

// Découpe les trames WebSocket reçues (serveur : non masquées).
static void process_frames(void)
{
	size_t pos = 0;
	while (rx_len - pos >= 2) {
		u8 *f = rx + pos;
		bool fin = f[0] & 0x80;
		int opcode = f[0] & 0x0F;
		u64 len = f[1] & 0x7F;
		size_t h = 2;
		if (len == 126) {
			if (rx_len - pos < 4)
				break;
			len = (f[2] << 8) | f[3];
			h = 4;
		} else if (len == 127) {
			if (rx_len - pos < 10)
				break;
			len = 0;
			for (int i = 2; i < 10; i++)
				len = (len << 8) | f[i];
			h = 10;
		}
		if (f[1] & 0x80)
			h += 4;  // trame masquée (ne devrait pas arriver)
		if (len > RX_MAX) {
			schedule_retry("message trop long");
			return;
		}
		if (rx_len - pos < h + len)
			break;
		u8 *payload = f + h;
		if (opcode == 9) {  // ping -> pong
			ws_send(10, (const char *)payload, len);
		} else if (opcode == 8) {
			schedule_retry("fermé par OBS");
			return;
		} else if (opcode == 1 || opcode == 0) {
			char *nm = realloc(msg, msg_len + len + 1);
			if (!nm) {
				schedule_retry("mémoire");
				return;
			}
			msg = nm;
			memcpy(msg + msg_len, payload, len);
			msg_len += len;
			msg[msg_len] = 0;
			if (fin) {
				on_message(msg);
				msg_len = 0;
				if (sock < 0)
					return;
			}
		}
		pos += h + len;
	}
	memmove(rx, rx + pos, rx_len - pos);
	rx_len -= pos;
}

// --- Connexion ------------------------------------------------------------------------------

// La connexion TCP se fait dans un fil à part, en mode bloquant : la connexion
// non bloquante (connect + poll) n'est pas fiable avec la pile réseau de la 3DS.
static Thread conn_thread;
static volatile int conn_done = 0;   // 0 en cours, 1 réussi, -1 échec
static volatile int conn_fd = -1, conn_errno = 0;
static struct sockaddr_in conn_addr;

static void connect_thread(void *unused)
{
	(void)unused;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		conn_errno = errno;
		conn_done = -1;
		return;
	}
	if (connect(fd, (struct sockaddr *)&conn_addr, sizeof conn_addr) < 0) {
		conn_errno = errno;
		close(fd);
		conn_done = -1;
		return;
	}
	conn_fd = fd;
	conn_done = 1;
}

static void do_connect(void)
{
	close_sock();
	if (conn_thread) {
		// Un essai précédent est encore bloqué dans connect() : on attend sa fin.
		if (!conn_done)
			return;
		threadJoin(conn_thread, U64_MAX);
		threadFree(conn_thread);
		conn_thread = NULL;
		if (conn_done == 1 && conn_fd >= 0)
			close(conn_fd);
	}
	if (!g_config.obs_host[0]) {
		info.state = OBS_OFF;
		set_status("OBS : non configuré (tuile Réglages)");
		return;
	}
	memset(&conn_addr, 0, sizeof conn_addr);
	conn_addr.sin_family = AF_INET;
	conn_addr.sin_port = htons(g_config.obs_port ? g_config.obs_port : 4455);
	if (!inet_aton(g_config.obs_host, &conn_addr.sin_addr)) {
		struct hostent *he = gethostbyname(g_config.obs_host);
		if (!he || !he->h_addr_list[0]) {
			schedule_retry("adresse introuvable");
			return;
		}
		memcpy(&conn_addr.sin_addr, he->h_addr_list[0], sizeof conn_addr.sin_addr);
	}
	fprintf(stderr, "[obs] connexion a %s:%d\n", inet_ntoa(conn_addr.sin_addr), ntohs(conn_addr.sin_port));
	conn_done = 0;
	conn_fd = -1;
	conn_errno = 0;
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	conn_thread = threadCreate(connect_thread, NULL, 16 * 1024, prio + 1, -2, false);
	if (!conn_thread) {
		schedule_retry("fil de connexion");
		return;
	}
	info.state = OBS_CONNECTING;
	connect_started = osGetTime();
	set_status("Connexion à OBS (%s)...", g_config.obs_host);
}

static void send_upgrade(void)
{
	u8 key_raw[16];
	for (int i = 0; i < 16; i++)
		key_raw[i] = rand();
	char key[32];
	size_t olen = 0;
	mbedtls_base64_encode((unsigned char *)key, sizeof key, &olen, key_raw, sizeof key_raw);
	key[olen] = 0;
	char req[512];
	int n = snprintf(req, sizeof req,
	                 "GET / HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	                 "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n"
	                 "Sec-WebSocket-Protocol: obswebsocket.json\r\n\r\n",
	                 g_config.obs_host, g_config.obs_port ? g_config.obs_port : 4455, key);
	if (!send_all(req, n))
		schedule_retry("connexion perdue");
	info.state = OBS_HANDSHAKE;
}

void obs_start(void)
{
	if (!rx)
		rx = malloc(RX_MAX + 16);
	retry_delay = 2;
	memset(&info.scene_count, 0, sizeof info - offsetof(ObsInfo, scene_count));
	do_connect();
}

void obs_stop(void)
{
	close_sock();
	info.state = OBS_OFF;
}

void obs_poll(void)
{
	u64 now = osGetTime();
	if (info.state == OBS_WAIT_RETRY && now >= retry_at)
		do_connect();
	if (info.state == OBS_CONNECTING) {
		if (conn_done == 0) {
			if (now - connect_started > 8000 && now - connect_started < 8100)
				set_status("OBS ne répond pas (IP, pare-feu du PC ?)");
			return;
		}
		threadJoin(conn_thread, U64_MAX);
		threadFree(conn_thread);
		conn_thread = NULL;
		if (conn_done < 0) {
			fprintf(stderr, "[obs] connect : errno %d (%s)\n", conn_errno, strerror(conn_errno));
			schedule_retry(conn_errno == ECONNREFUSED ? "connexion refusée (serveur WebSocket actif ?)"
			                                          : "OBS injoignable (IP, pare-feu du PC ?)");
			return;
		}
		sock = conn_fd;
		conn_fd = -1;
		fprintf(stderr, "[obs] connecte, demande WebSocket\n");
		fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);
		send_upgrade();
		return;
	}
	if (sock < 0)
		return;
	for (;;) {
		if (rx_len >= RX_MAX) {
			schedule_retry("message trop long");
			return;
		}
		ssize_t n = recv(sock, rx + rx_len, RX_MAX - rx_len, 0);
		if (n > 0) {
			rx_len += n;
			if (!upgraded) {
				rx[rx_len] = 0;
				char *end = strstr((char *)rx, "\r\n\r\n");
				if (!end)
					continue;
				fprintf(stderr, "[obs] reponse HTTP : %.60s\n", (char *)rx);
				if (strncmp((char *)rx, "HTTP/1.1 101", 12)) {
					schedule_retry("pas un serveur obs-websocket");
					return;
				}
				upgraded = true;
				size_t hl = end + 4 - (char *)rx;
				memmove(rx, rx + hl, rx_len - hl);
				rx_len -= hl;
			}
			process_frames();
			if (sock < 0)
				return;
			continue;
		}
		if (n == 0) {
			schedule_retry("connexion fermée");
			return;
		}
		if (errno != EAGAIN && errno != EWOULDBLOCK)
			schedule_retry("connexion perdue");
		return;
	}
}

// --- Commandes --------------------------------------------------------------------------------

void obs_set_scene(const char *name)
{
	char esc[160], data[200];
	json_escape(name, esc, sizeof esc);
	snprintf(data, sizeof data, "{\"sceneName\":\"%s\"}", esc);
	request("SetCurrentProgramScene", "set_scene", data);
}

void obs_toggle_stream(void) { request("ToggleStream", "toggle_stream", NULL); }
void obs_toggle_record(void) { request("ToggleRecord", "toggle_record", NULL); }

void obs_toggle_mute(const char *input)
{
	char esc[160], data[200];
	json_escape(input, esc, sizeof esc);
	snprintf(data, sizeof data, "{\"inputName\":\"%s\"}", esc);
	request("ToggleInputMute", "toggle_mute", data);
}

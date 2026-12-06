#include "irc.h"

#include <3ds.h>
#include <arpa/inet.h>
#include <citro2d.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "chat.h"

#define IRC_HOST "irc.chat.twitch.tv"
#define IRC_PORT 6667

static int sock = -1;
static IrcState state = IRC_OFF;
static char channel[64];
static char inbuf[8192];
static size_t inlen = 0;
static u64 retry_at = 0, last_rx = 0, ping_sent = 0;
static int retry_delay = 2;
static char status[96] = "Hors ligne";
static char room_id[24];

IrcState irc_state(void) { return state; }
const char *irc_status_text(void) { return status; }
const char *irc_room_id(void) { return room_id; }

static const u32 COL_SYS = 0xFF909090;  // ABGR

static void send_line(const char *fmt, ...)
{
	if (sock < 0)
		return;
	char buf[600];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof buf - 3)
		n = sizeof buf - 3;
	buf[n++] = '\r';
	buf[n++] = '\n';
	send(sock, buf, n, 0);
}

static void close_sock(void)
{
	if (sock >= 0)
		close(sock);
	sock = -1;
	inlen = 0;
}

static void schedule_retry(const char *why)
{
	close_sock();
	state = IRC_WAIT_RETRY;
	snprintf(status, sizeof status, "%s - nouvel essai dans %d s", why, retry_delay);
	retry_at = osGetTime() + retry_delay * 1000;
	if (retry_delay < 30)
		retry_delay *= 2;
}

static void do_connect(void)
{
	state = IRC_CONNECTING;
	snprintf(status, sizeof status, "Connexion à #%s...", channel);

	struct hostent *he = gethostbyname(IRC_HOST);
	if (!he || !he->h_addr_list[0]) {
		schedule_retry("Pas de réseau (DNS)");
		return;
	}
	sock = socket(AF_INET, SOCK_STREAM, 0);
	if (sock < 0) {
		schedule_retry("Erreur socket");
		return;
	}
	struct sockaddr_in addr = {0};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(IRC_PORT);
	memcpy(&addr.sin_addr, he->h_addr_list[0], sizeof addr.sin_addr);
	if (connect(sock, (struct sockaddr *)&addr, sizeof addr) < 0) {
		schedule_retry("Connexion refusée");
		return;
	}
	fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);

	// Anonyme : PASS quelconque + pseudo justinfanNNNNN (lecture seule).
	send_line("CAP REQ :twitch.tv/tags twitch.tv/commands");
	send_line("PASS SCHMOOPIIE");
	send_line("NICK justinfan%d", 10000 + rand() % 80000);
	send_line("JOIN #%s", channel);
	last_rx = osGetTime();
	ping_sent = 0;
}

void irc_start(const char *ch)
{
	close_sock();
	snprintf(channel, sizeof channel, "%s", ch);
	for (char *c = channel; *c; c++)
		if (*c >= 'A' && *c <= 'Z')
			*c += 'a' - 'A';
	retry_delay = 2;
	room_id[0] = 0;
	chat_init();
	if (!channel[0]) {
		state = IRC_OFF;
		snprintf(status, sizeof status, "Aucune chaîne (SELECT pour en choisir une)");
		return;
	}
	do_connect();
}

void irc_stop(void)
{
	close_sock();
	state = IRC_OFF;
}

// --- Analyse des messages IRC -------------------------------------------------

// Valeur d'un tag IRCv3 (@clé=valeur;...) ; échappements \s \: \\ décodés.
static bool tag_get(const char *tags, const char *key, char *out, size_t outsz)
{
	size_t klen = strlen(key);
	const char *p = tags;
	while (p && *p) {
		if (!strncmp(p, key, klen) && p[klen] == '=') {
			p += klen + 1;
			size_t n = 0;
			while (*p && *p != ';' && n + 1 < outsz) {
				if (*p == '\\' && p[1]) {
					p++;
					char c = *p == 's' ? ' ' : *p == ':' ? ';' : *p == 'n' ? ' ' : *p == 'r' ? ' ' : *p;
					out[n++] = c;
				} else {
					out[n++] = *p;
				}
				p++;
			}
			out[n] = 0;
			return true;
		}
		p = strchr(p, ';');
		if (p)
			p++;
	}
	out[0] = 0;
	return false;
}

static u32 parse_color(const char *hex, const char *name)
{
	if (hex[0] == '#' && strlen(hex) == 7) {
		unsigned v = strtoul(hex + 1, NULL, 16);
		u8 r = v >> 16, g = v >> 8, b = v;
		// Couleurs trop sombres sur fond noir : on les éclaircit.
		if (r + g + b < 180) {
			r = r / 2 + 100;
			g = g / 2 + 100;
			b = b / 2 + 100;
		}
		return C2D_Color32(r, g, b, 0xFF);
	}
	// Pas de couleur choisie : couleur stable dérivée du pseudo (comme Twitch).
	static const u32 palette[] = { 0xFF0000FF, 0xFFFF0000, 0xFF00FF00, 0xFF2222B2, 0xFF507FFF,
	                               0xFF32CD9A, 0xFF0045FF, 0xFF578B2E, 0xFF20A5DA, 0xFF1E69D2,
	                               0xFFA09E5F, 0xFFFF901E, 0xFFB469FF, 0xFFE22B8A, 0xFF7FFF00 };
	unsigned h = 0;
	for (const char *c = name; *c; c++)
		h = h * 31 + (unsigned char)*c;
	return palette[h % (sizeof palette / sizeof palette[0])];
}

static void handle_line(char *line)
{
	char *tags = NULL, *prefix = NULL;
	if (line[0] == '@') {
		tags = line + 1;
		line = strchr(line, ' ');
		if (!line)
			return;
		*line++ = 0;
	}
	if (line[0] == ':') {
		prefix = line + 1;
		line = strchr(line, ' ');
		if (!line)
			return;
		*line++ = 0;
	}
	char *cmd = line;
	char *params = strchr(line, ' ');
	if (params)
		*params++ = 0;
	char *trailing = params ? strstr(params, " :") : NULL;
	if (trailing) {
		*trailing = 0;
		trailing += 2;
	} else if (params && params[0] == ':') {
		trailing = params + 1;
	}

	if (tags) {
		char rid[24];
		if (tag_get(tags, "room-id", rid, sizeof rid) && rid[0])
			snprintf(room_id, sizeof room_id, "%s", rid);
	}

	char user[32] = "";
	if (prefix) {
		size_t n = strcspn(prefix, "!");
		if (n >= sizeof user)
			n = sizeof user - 1;
		memcpy(user, prefix, n);
		user[n] = 0;
	}

	if (!strcmp(cmd, "PING")) {
		send_line("PONG :%s", trailing ? trailing : "tmi.twitch.tv");
	} else if (!strcmp(cmd, "PONG")) {
		ping_sent = 0;
	} else if (!strcmp(cmd, "001")) {
		snprintf(status, sizeof status, "Connecté, entrée dans #%s...", channel);
	} else if (!strcmp(cmd, "JOIN") && !strncmp(user, "justinfan", 9)) {
		state = IRC_JOINED;
		retry_delay = 2;
		snprintf(status, sizeof status, "#%s", channel);
		char msg[128];
		snprintf(msg, sizeof msg, "Connecté au chat de %s.", channel);
		chat_system(msg, COL_SYS);
	} else if (!strcmp(cmd, "PRIVMSG") && trailing) {
		char name[48], color[16], badges[128], badge[16] = "";
		u32 badge_col = 0;
		if (!tags || !tag_get(tags, "display-name", name, sizeof name) || !name[0])
			snprintf(name, sizeof name, "%s", user);
		if (tags)
			tag_get(tags, "color", color, sizeof color);
		else
			color[0] = 0;
		if (tags && tag_get(tags, "badges", badges, sizeof badges)) {
			if (strstr(badges, "broadcaster/")) {
				snprintf(badge, sizeof badge, "★ ");
				badge_col = C2D_Color32(0xE9, 0x19, 0x16, 0xFF);
			} else if (strstr(badges, "moderator/")) {
				snprintf(badge, sizeof badge, "MOD ");
				badge_col = C2D_Color32(0x00, 0xAD, 0x03, 0xFF);
			} else if (strstr(badges, "vip/")) {
				snprintf(badge, sizeof badge, "VIP ");
				badge_col = C2D_Color32(0xE0, 0x05, 0xB9, 0xFF);
			} else if (strstr(badges, "subscriber/")) {
				snprintf(badge, sizeof badge, "SUB ");
				badge_col = C2D_Color32(0x91, 0x46, 0xFF, 0xFF);
			}
		}
		char nm[64];
		u32 text_col = 0xFFFFFFFF;
		// /me : message en couleur du pseudo
		if (!strncmp(trailing, "\001ACTION ", 8)) {
			trailing += 8;
			char *end = strchr(trailing, '\001');
			if (end)
				*end = 0;
			snprintf(nm, sizeof nm, "%s ", name);
			text_col = parse_color(color, user);
		} else {
			snprintf(nm, sizeof nm, "%s: ", name);
		}
		chat_add(user, badge, badge_col, nm, parse_color(color, user), trailing, text_col);
		if (tags) {
			char mid[40], uid[24];
			tag_get(tags, "id", mid, sizeof mid);
			tag_get(tags, "user-id", uid, sizeof uid);
			chat_set_ids(mid, uid);
		}
	} else if (!strcmp(cmd, "USERNOTICE")) {
		// Abonnements, raids, annonces... : message système de Twitch.
		char sys[256];
		if (tags && tag_get(tags, "system-msg", sys, sizeof sys) && sys[0])
			chat_add("", "", 0, "", 0, sys, C2D_Color32(0xBF, 0x94, 0xFF, 0xFF));
		if (trailing && trailing[0]) {
			char name[48];
			if (!tags || !tag_get(tags, "display-name", name, sizeof name) || !name[0])
				snprintf(name, sizeof name, "%s", user);
			char nm[64];
			snprintf(nm, sizeof nm, "%s: ", name);
			chat_add(user, "", 0, nm, C2D_Color32(0xBF, 0x94, 0xFF, 0xFF), trailing, 0xFFFFFFFF);
		}
	} else if (!strcmp(cmd, "CLEARCHAT")) {
		if (trailing && trailing[0])
			chat_clear_user(trailing);
		else
			chat_clear_all();
	} else if (!strcmp(cmd, "CLEARMSG")) {
		char mid[40];
		if (tags && tag_get(tags, "target-msg-id", mid, sizeof mid))
			chat_delete_msg(mid);
	} else if (!strcmp(cmd, "NOTICE") && trailing) {
		chat_system(trailing, COL_SYS);
	} else if (!strcmp(cmd, "RECONNECT")) {
		schedule_retry("Twitch demande une reconnexion");
		retry_at = osGetTime();
	}
}

void irc_poll(void)
{
	u64 now = osGetTime();
	if (state == IRC_WAIT_RETRY) {
		if (now >= retry_at)
			do_connect();
		return;
	}
	if (sock < 0)
		return;

	for (;;) {
		if (inlen >= sizeof inbuf - 1)
			inlen = 0;  // ligne absurde : on jette
		ssize_t n = recv(sock, inbuf + inlen, sizeof inbuf - 1 - inlen, 0);
		if (n > 0) {
			inlen += n;
			last_rx = now;
			inbuf[inlen] = 0;
			char *start = inbuf, *nl;
			while ((nl = strstr(start, "\r\n"))) {
				*nl = 0;
				handle_line(start);
				if (sock < 0)
					return;
				start = nl + 2;
			}
			inlen -= start - inbuf;
			memmove(inbuf, start, inlen);
			continue;
		}
		if (n == 0) {
			schedule_retry("Connexion fermée");
			return;
		}
		if (errno != EAGAIN && errno != EWOULDBLOCK) {
			schedule_retry("Connexion perdue");
			return;
		}
		break;
	}

	// Connexion silencieuse : PING de contrôle, puis reconnexion sans réponse.
	if (!ping_sent && now - last_rx > 240000) {
		send_line("PING :tmi.twitch.tv");
		ping_sent = now;
	} else if (ping_sent && now - ping_sent > 15000) {
		schedule_retry("Plus de réponse");
	}
}

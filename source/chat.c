#include "chat.h"

#include <citro2d.h>
#include <stdio.h>
#include <string.h>

#define MAX_LINES 300

static ChatLine lines[MAX_LINES];
static int first = 0, count = 0;
static u32 next_msg_id = 1;
static int last_head = -1;  // index absolu (non circulaire) de la 1re ligne du dernier message

void chat_init(void)
{
	first = count = 0;
	last_head = -1;
}

int chat_count(void) { return count; }

const ChatLine *chat_get(int i)
{
	return &lines[(first + i) % MAX_LINES];
}

static ChatLine *push_line(void)
{
	ChatLine *l;
	if (count < MAX_LINES) {
		l = &lines[(first + count) % MAX_LINES];
		count++;
	} else {
		l = &lines[first];
		first = (first + 1) % MAX_LINES;
	}
	memset(l, 0, sizeof *l);
	return l;
}

// Décode un caractère UTF-8 ; renvoie sa longueur en octets.
static int utf8_next(const char *s, u32 *cp)
{
	const unsigned char *u = (const unsigned char *)s;
	if (u[0] < 0x80) { *cp = u[0]; return 1; }
	if ((u[0] & 0xE0) == 0xC0 && u[1]) { *cp = ((u[0] & 0x1F) << 6) | (u[1] & 0x3F); return 2; }
	if ((u[0] & 0xF0) == 0xE0 && u[1] && u[2]) {
		*cp = ((u[0] & 0x0F) << 12) | ((u[1] & 0x3F) << 6) | (u[2] & 0x3F);
		return 3;
	}
	if ((u[0] & 0xF8) == 0xF0 && u[1] && u[2] && u[3]) {
		*cp = ((u[0] & 0x07) << 18) | ((u[1] & 0x3F) << 12) | ((u[2] & 0x3F) << 6) | (u[3] & 0x3F);
		return 4;
	}
	*cp = '?';
	return 1;
}

static float char_width(u32 cp)
{
	int glyph = C2D_FontGlyphIndexFromCodePoint(NULL, cp);
	charWidthInfo_s *w = C2D_FontGetCharWidthInfo(NULL, glyph);
	return w ? w->charWidth * CHAT_TEXT_SCALE : 6.0f;
}

static float text_width(const char *s)
{
	float w = 0;
	while (*s) {
		u32 cp;
		s += utf8_next(s, &cp);
		w += char_width(cp);
	}
	return w;
}

// Les caractères absents de la police système (émojis...) sont remplacés.
static bool printable(u32 cp)
{
	if (cp < 0x20)
		return false;
	if (cp >= 0x1F000 || (cp >= 0x2600 && cp <= 0x27BF && cp != 0x2605 && cp != 0x2606))
		return false;
	return true;
}

void chat_add(const char *user, const char *badge, u32 badge_color, const char *name, u32 name_color,
              const char *text, u32 text_color)
{
	u32 id = next_msg_id++;
	ChatLine *l = push_line();
	last_head = (int)id;
	snprintf(l->badge, sizeof l->badge, "%s", badge ? badge : "");
	l->badge_color = badge_color;
	snprintf(l->name, sizeof l->name, "%s", name ? name : "");
	l->name_color = name_color;
	l->text_color = text_color;
	l->msg_id = id;
	snprintf(l->user, sizeof l->user, "%s", user ? user : "");

	// Découpage en lignes : on coupe après le dernier espace qui tient.
	float x = text_width(l->badge) + text_width(l->name);
	size_t len = 0, last_space = 0;
	const char *p = text;
	while (*p) {
		u32 cp;
		int n = utf8_next(p, &cp);
		const int adv = n;  // octets à sauter dans le texte d'origine
		char buf[5];
		const char *src = p;
		if (!printable(cp)) {
			if (cp < 0x20) {
				p += adv;
				continue;
			}
			cp = 0x25A1;  // □
			buf[0] = (char)0xE2; buf[1] = (char)0x96; buf[2] = (char)0xA1;
			src = buf;
			n = 3;
		}
		float w = char_width(cp);
		if ((x + w > CHAT_WIDTH && len > 0) || len + n >= sizeof l->text - 1) {
			// Nouvelle ligne : on reprend après le dernier espace si possible.
			char rest[256] = "";
			if (last_space > 0 && cp != ' ') {
				snprintf(rest, sizeof rest, "%s", l->text + last_space);
				l->text[last_space] = 0;
			}
			ChatLine *nl = push_line();
			nl->text_color = text_color;
			nl->msg_id = id;
			snprintf(nl->user, sizeof nl->user, "%s", l->user);
			snprintf(nl->text, sizeof nl->text, "  %s", rest);
			l = nl;
			len = strlen(l->text);
			x = text_width(l->text);
			last_space = 0;
			if (cp == ' ') {
				p += adv;
				continue;
			}
		}
		memcpy(l->text + len, src, n);
		len += n;
		l->text[len] = 0;
		x += w;
		if (cp == ' ')
			last_space = len;
		p += adv;
	}
}

void chat_set_ids(const char *tw_id, const char *user_id)
{
	for (int i = count - 1; i >= 0; i--) {
		ChatLine *l = &lines[(first + i) % MAX_LINES];
		if (l->msg_id != (u32)last_head)
			break;
		snprintf(l->tw_id, sizeof l->tw_id, "%s", tw_id ? tw_id : "");
		snprintf(l->user_id, sizeof l->user_id, "%s", user_id ? user_id : "");
	}
}

static void mark_deleted(ChatLine *l)
{
	l->deleted = true;
	if (l->name[0])
		snprintf(l->text, sizeof l->text, "<message supprimé>");
	else
		l->text[0] = 0;
	l->text_color = C2D_Color32(0x80, 0x80, 0x80, 0xFF);
}

void chat_delete_msg(const char *tw_id)
{
	if (!tw_id || !tw_id[0])
		return;
	for (int i = 0; i < count; i++) {
		ChatLine *l = &lines[(first + i) % MAX_LINES];
		if (!strcmp(l->tw_id, tw_id))
			mark_deleted(l);
	}
}

void chat_system(const char *text, u32 color)
{
	chat_add("", "", 0, "", 0, text, color);
}

void chat_clear_user(const char *user)
{
	for (int i = 0; i < count; i++) {
		ChatLine *l = &lines[(first + i) % MAX_LINES];
		if (l->user[0] && !strcmp(l->user, user))
			mark_deleted(l);
	}
}

void chat_clear_all(void)
{
	first = count = 0;
	chat_system("Le chat a été effacé par un modérateur.", C2D_Color32(0x90, 0x90, 0x90, 0xFF));
}

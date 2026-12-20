// Twitch 3DS — gestionnaire de stream Twitch pour (New) 3DS.
//
// Écran du haut : chat de la chaîne en direct.
// Écran du bas  : actions rapides (comme le gestionnaire de stream de l'appli
//                 mobile Twitch) ; elles demanderont la connexion au compte.
//
// Écran du bas en deux onglets : TWITCH (actions rapides) et DECK (télécommande
// d'OBS : live, enregistrement, micro, scènes). L passe de l'un à l'autre.
//
// Commandes : croix haut/bas = choisir un message, A = le modérer (timeout,
// ban, suppression), B = retour, stick = faire défiler le chat, R = revenir en
// bas, L = onglet Twitch/Deck, SELECT = changer de chaîne, START = quitter.

#include <3ds.h>
#include <citro2d.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "chat.h"
#include "config.h"
#include "irc.h"
#include "obs.h"
#include "overlay.h"
#include "twitch.h"

#define SOC_BUFFER_SIZE 0x100000

// Couleurs (format citro2d 0xAABBGGRR ; macro constante, utilisable dans les tableaux)
#define RGBA(r, g, b, a) ((u32)(r) | ((u32)(g) << 8) | ((u32)(b) << 16) | ((u32)(a) << 24))
#define COL_BG        RGBA(0x0E, 0x0E, 0x10, 0xFF)
#define COL_PANEL     RGBA(0x1F, 0x1F, 0x23, 0xFF)
#define COL_HEADER    RGBA(0x18, 0x18, 0x1B, 0xFF)
#define COL_TEXT      RGBA(0xEF, 0xEF, 0xF1, 0xFF)
#define COL_DIM       RGBA(0xAD, 0xAD, 0xB8, 0xFF)
#define COL_PURPLE    RGBA(0x91, 0x47, 0xFF, 0xFF)
#define COL_BLUE      RGBA(0x1F, 0x69, 0xFF, 0xFF)
#define COL_PINK      RGBA(0xC4, 0x1B, 0xA8, 0xFF)
#define COL_RED       RGBA(0xEB, 0x04, 0x00, 0xFF)
#define COL_GRAY      RGBA(0x53, 0x53, 0x5F, 0xFF)
#define COL_LIVE      RGBA(0xEB, 0x04, 0x00, 0xFF)
#define COL_GREEN     RGBA(0x00, 0xA8, 0x4A, 0xFF)
#define COL_SCENE     RGBA(0x2E, 0x2E, 0x38, 0xFF)
#define COL_TEAL      RGBA(0x00, 0x80, 0x80, 0xFF)

static C2D_TextBuf textbuf;
// Profondeur du texte : citro2d trie par profondeur, le texte d'un bandeau doit
// passer devant son fond.
static float text_z = 0.5f;
static int scroll = 0;  // lignes remontées depuis le bas du chat
static u32 sel = 0;     // message sélectionné (ChatLine.msg_id), 0 = aucun
enum { MODE_TWITCH, MODE_DECK };
static int ui_mode = MODE_TWITCH;  // onglet de l'écran du bas

#define VISIBLE_LINES (int)((240 - 20 - 4) / CHAT_LINE_H)

// Index de la première ligne d'un message
static int head_of(u32 id)
{
	for (int i = chat_count() - 1; i >= 0; i--) {
		const ChatLine *l = chat_get(i);
		if (l->msg_id == id && l->name[0])
			return i;
	}
	return -1;
}

// Sélection du message précédent (dir < 0) ou suivant (dir > 0) d'un spectateur.
static void select_step(int dir)
{
	int n = chat_count();
	int h = sel ? head_of(sel) : -1;
	int i = h >= 0 ? h + dir : (dir < 0 ? n - 1 : n);
	for (; i >= 0 && i < n; i += dir) {
		const ChatLine *l = chat_get(i);
		if (l->name[0] && l->user_id[0] && l->msg_id != sel) {
			sel = l->msg_id;
			// Garder le message à l'écran
			int last = n - 1 - scroll, firstv = last - VISIBLE_LINES + 1;
			if (i > last)
				scroll = n - 1 - i;
			else if (i < firstv)
				scroll = n - 1 - (i + VISIBLE_LINES - 1);
			if (scroll < 0)
				scroll = 0;
			return;
		}
	}
	if (dir > 0)
		sel = 0;  // après le dernier message : plus de sélection
}

// --- Panneau de modération (écran du bas) ---
static struct {
	bool open;
	char name[64], user_id[24], tw_id[40], room[24], text[96];
	bool confirm_ban;
} mod;


// --- Texte ---------------------------------------------------------------------

static float draw_text(const char *s, float x, float y, float scale, u32 color)
{
	if (!s || !*s)
		return 0;
	C2D_Text t;
	C2D_TextParse(&t, textbuf, s);
	C2D_TextOptimize(&t);
	C2D_DrawText(&t, C2D_WithColor, x, y, text_z, scale, scale, color);
	float w;
	C2D_TextGetDimensions(&t, scale, scale, &w, NULL);
	return w;
}

static float text_w(const char *s, float scale)
{
	C2D_Text t;
	C2D_TextParse(&t, textbuf, s);
	float w;
	C2D_TextGetDimensions(&t, scale, scale, &w, NULL);
	return w;
}

static void draw_centered(const char *s, float cx, float y, float scale, u32 color)
{
	draw_text(s, cx - text_w(s, scale) / 2, y, scale, color);
}

// --- Écran du haut : chat -----------------------------------------------------------

#define TOP_W 400
#define TOP_H 240
#define HEADER_H 20

static void draw_top(void)
{
	C2D_DrawRectSolid(0, 0, 0, TOP_W, HEADER_H, COL_HEADER);
	u32 dot = irc_state() == IRC_JOINED ? C2D_Color32(0x00, 0xC8, 0x53, 0xFF) : COL_GRAY;
	C2D_DrawCircleSolid(10, HEADER_H / 2, 0.5f, 4, dot);
	draw_text(irc_status_text(), 20, 3, 0.5f, COL_TEXT);
	// En haut à droite : spectateurs, « EN DIRECT » (OBS ou API Twitch), « REC » (OBS)
	const ObsInfo *o = obs_info();
	bool obs_ok = o->state == OBS_READY;
	int viewers = 0;
	bool tw_live = twitch_stream(&viewers);
	float x = TOP_W - 6;
	if (obs_ok && o->recording) {
		x -= text_w("REC", 0.45f);
		draw_text("REC", x, 4, 0.45f, COL_TEXT);
		x -= 10;
		C2D_DrawCircleSolid(x + 4, HEADER_H / 2, 0.5f, 4, COL_RED);
		x -= 8;
	}
	if ((obs_ok && o->streaming) || tw_live) {
		x -= text_w("EN DIRECT", 0.45f) + 6;
		C2D_DrawRectSolid(x - 3, 3, 0.4f, text_w("EN DIRECT", 0.45f) + 6, 14, COL_RED);
		text_z = 0.6f;
		draw_text("EN DIRECT", x, 4, 0.45f, COL_TEXT);
		text_z = 0.5f;
		x -= 8;
	}
	if (tw_live) {
		char v[32];
		snprintf(v, sizeof v, "%d spectateur%s", viewers, viewers > 1 ? "s" : "");
		x -= text_w(v, 0.45f);
		C2D_DrawRectSolid(x - 4, 3, 0.4f, text_w(v, 0.45f) + 8, 14, COL_HEADER);  // par-dessus un statut long
		text_z = 0.6f;
		draw_text(v, x, 4, 0.45f, COL_DIM);
		text_z = 0.5f;
	}

	int n = chat_count();
	int visible = (int)((TOP_H - HEADER_H - 4) / CHAT_LINE_H);
	int max_scroll = n > visible ? n - visible : 0;
	if (scroll > max_scroll)
		scroll = max_scroll;
	int last = n - 1 - scroll;
	float y = TOP_H - CHAT_LINE_H - 2;
	for (int i = last; i >= 0 && y >= HEADER_H; i--, y -= CHAT_LINE_H) {
		const ChatLine *l = chat_get(i);
		if (sel && l->msg_id == sel)
			C2D_DrawRectSolid(0, y, 0.2f, TOP_W, CHAT_LINE_H, C2D_Color32(0x91, 0x47, 0xFF, 0x60));
		float x = 4;
		x += draw_text(l->badge, x, y, CHAT_TEXT_SCALE, l->badge_color);
		x += draw_text(l->name, x, y, CHAT_TEXT_SCALE, l->name_color);
		draw_text(l->text, x, y, CHAT_TEXT_SCALE, l->text_color);
	}
	if (scroll > 0) {
		C2D_DrawRectSolid(120, TOP_H - 18, 0.6f, 160, 16, COL_PURPLE);
		text_z = 0.7f;
		draw_centered("Plus de messages en bas", 200, TOP_H - 17, 0.45f, COL_TEXT);
		text_z = 0.5f;
	}
}

// --- Écran du bas : actions rapides ----------------------------------------------------

#define BOT_W 320
#define BOT_H 240

typedef struct {
	const char *label;  // deux lignes max, séparées par '\n'
	u32 color;
	const char *todo;   // message affiché tant que l'action n'est pas branchée
} Tile;

static const Tile tiles[] = {
	{ "Modifier les\ninfos du stream", COL_PURPLE, "Titre et catégorie" },
	{ "Chat en\némoticônes", COL_BLUE, "Mode émoticônes uniquement" },
	{ "Chat réservé\naux followers", COL_BLUE, "Mode followers" },
	{ "Créer un\nsondage", COL_PINK, "Sondage" },
	{ "Lancer un\nraid", COL_PINK, "Raid" },
	{ "Mode\nbouclier", COL_RED, "Mode bouclier" },
	{ "Mode\nlent", COL_BLUE, "Mode lent" },
	{ "Chat réservé\naux abonnés", COL_BLUE, "Mode abonnés" },
	{ "Ajouter un\nmarqueur", COL_PURPLE, "Marqueur de stream" },
	{ "Créer un\nclip", COL_PURPLE, "Clip" },
	{ "Lancer une\npub", COL_PURPLE, "Publicité" },
	{ "Connexion\nTwitch", COL_GRAY, "Connexion au compte" },
};
#define TILE_COUNT (int)(sizeof tiles / sizeof tiles[0])
#define COLS 3
#define TILE_GAP 5
#define GRID_TOP 22
#define TILE_W ((BOT_W - TILE_GAP * (COLS + 1)) / COLS)
#define TILE_H ((BOT_H - GRID_TOP - TILE_GAP * 5) / 4)

static int pressed_tile = -1;
static int pressed_mod = -1;
static char toast[160];
static u64 toast_until = 0;

static void tile_rect(int i, int *x, int *y)
{
	*x = TILE_GAP + (i % COLS) * (TILE_W + TILE_GAP);
	*y = GRID_TOP + TILE_GAP + (i / COLS) * (TILE_H + TILE_GAP);
}

static int tile_at(int px, int py)
{
	for (int i = 0; i < TILE_COUNT; i++) {
		int x, y;
		tile_rect(i, &x, &y);
		if (px >= x && px < x + TILE_W && py >= y && py < y + TILE_H)
			return i;
	}
	return -1;
}

static void show_toast(const char *msg)
{
	snprintf(toast, sizeof toast, "%s", msg);
	toast_until = osGetTime() + 3500;
}

typedef struct {
	const char *label;
	u32 color;
	int action;
	const char *duration;
} ModButton;

static const ModButton mod_buttons[] = {
	{ "Supprimer\nle message", COL_BLUE, ACT_MOD_DELETE, "" },
	{ "Timeout\n1 minute", COL_PINK, ACT_MOD_TIMEOUT, "60" },
	{ "Timeout\n10 minutes", COL_PINK, ACT_MOD_TIMEOUT, "600" },
	{ "Timeout\n1 heure", COL_PINK, ACT_MOD_TIMEOUT, "3600" },
	{ "Bannir", COL_RED, ACT_MOD_BAN, "" },
	{ "Débannir", COL_GRAY, ACT_MOD_UNBAN, "" },
};
#define MOD_COUNT (int)(sizeof mod_buttons / sizeof mod_buttons[0])
#define MOD_TOP 76
#define MOD_W ((320 - 5 * 3) / 2)
#define MOD_H ((240 - MOD_TOP - 5 * 4 - 16) / 3)

static void mod_rect(int i, int *x, int *y)
{
	*x = 5 + (i % 2) * (MOD_W + 5);
	*y = MOD_TOP + 5 + (i / 2) * (MOD_H + 5);
}

static int mod_button_at(int px, int py)
{
	for (int i = 0; i < MOD_COUNT; i++) {
		int x, y;
		mod_rect(i, &x, &y);
		if (px >= x && px < x + MOD_W && py >= y && py < y + MOD_H)
			return i;
	}
	return -1;
}

static void open_mod_panel(void)
{
	int h = sel ? head_of(sel) : -1;
	if (h < 0)
		return;
	const ChatLine *l = chat_get(h);
	memset(&mod, 0, sizeof mod);
	snprintf(mod.name, sizeof mod.name, "%s", l->name);
	char *colon = strrchr(mod.name, ':');
	if (colon)
		*colon = 0;
	snprintf(mod.user_id, sizeof mod.user_id, "%s", l->user_id);
	snprintf(mod.tw_id, sizeof mod.tw_id, "%s", l->tw_id);
	snprintf(mod.room, sizeof mod.room, "%s", irc_room_id());
	snprintf(mod.text, sizeof mod.text, "%s", l->text);
	mod.open = true;
	ui_mode = MODE_TWITCH;
}

static void draw_mod_panel(int pressed)
{
	C2D_DrawRectSolid(0, 22, 0.05f, 320, 218, COL_BG);
	char title[96];
	snprintf(title, sizeof title, "Modérer %s", mod.name);
	draw_text(title, 6, 28, 0.6f, COL_TEXT);
	char excerpt[110];
	snprintf(excerpt, sizeof excerpt, "« %.80s »", mod.text);
	draw_text(excerpt, 6, 50, 0.42f, COL_DIM);
	for (int i = 0; i < MOD_COUNT; i++) {
		int x, y;
		mod_rect(i, &x, &y);
		u32 c = i == pressed ? COL_TEXT : mod_buttons[i].color;
		C2D_DrawRectSolid(x, y, 0.1f, MOD_W, MOD_H, c);
		char buf[64];
		snprintf(buf, sizeof buf, "%s",
		         mod_buttons[i].action == ACT_MOD_BAN && mod.confirm_ban ? "Confirmer\nle ban" : mod_buttons[i].label);
		u32 tc = i == pressed ? COL_BG : COL_TEXT;
		float cx = x + MOD_W / 2.0f;
		char *second = strchr(buf, '\n');
		if (second) {
			*second++ = 0;
			draw_centered(buf, cx, y + MOD_H / 2.0f - 13, 0.5f, tc);
			draw_centered(second, cx, y + MOD_H / 2.0f + 0, 0.5f, tc);
		} else {
			draw_centered(buf, cx, y + MOD_H / 2.0f - 7, 0.5f, tc);
		}
	}
	draw_centered("B : retour", 160, 240 - 15, 0.42f, COL_DIM);
}

static void on_mod_button(int i)
{
	const ModButton *b = &mod_buttons[i];
	if (b->action == ACT_MOD_BAN && !mod.confirm_ban) {
		mod.confirm_ban = true;
		show_toast("Touche encore « Confirmer le ban » pour bannir");
		return;
	}
	if (b->action == ACT_MOD_DELETE && !mod.tw_id[0]) {
		show_toast("Ce message ne peut pas être supprimé");
		return;
	}
	if (!mod.room[0]) {
		show_toast("Chaîne inconnue, patiente quelques secondes");
		return;
	}
	if (twitch_busy()) {
		show_toast("Patiente, une action est en cours...");
		return;
	}
	const char *target = b->action == ACT_MOD_DELETE ? mod.tw_id : mod.user_id;
	if (twitch_action((TwitchAction)b->action, target, b->duration, mod.room)) {
		show_toast("Envoi...");
		mod.open = false;
		sel = 0;
	}
}

// --- Choix de la catégorie (résultats de recherche) ---
#define CAT_MAX 5
static struct {
	int count;  // 0 = panneau fermé
	char ids[CAT_MAX][32], names[CAT_MAX][96];
	char title[160];  // nouveau titre à envoyer avec la catégorie (vide = inchangé)
} cat;
static int pressed_cat = -1;
#define CAT_TOP 48
#define CAT_ROW 32

static int cat_row_at(int px, int py)
{
	(void)px;
	for (int i = 0; i < cat.count; i++) {
		int y = CAT_TOP + i * (CAT_ROW + 4);
		if (py >= y && py < y + CAT_ROW)
			return i;
	}
	return -1;
}

static void draw_cat_panel(void)
{
	C2D_DrawRectSolid(0, 22, 0.05f, 320, 218, COL_BG);
	draw_text("Choisis la catégorie", 6, 26, 0.55f, COL_TEXT);
	for (int i = 0; i < cat.count; i++) {
		int y = CAT_TOP + i * (CAT_ROW + 4);
		C2D_DrawRectSolid(5, y, 0.1f, 310, CAT_ROW, i == pressed_cat ? COL_TEXT : COL_PURPLE);
		draw_text(cat.names[i], 12, y + 8, 0.5f, i == pressed_cat ? COL_BG : COL_TEXT);
	}
	draw_centered("B : annuler", 160, 240 - 15, 0.42f, COL_DIM);
}

static void on_cat_row(int i)
{
	if (twitch_action(ACT_EDIT_INFO, cat.title, cat.ids[i], cat.names[i])) {
		show_toast("Envoi...");
		cat.count = 0;
	} else {
		show_toast("Patiente, une action est en cours...");
	}
}

// --- Mode Deck : télécommande d'OBS ----------------------------------------------------


enum { DK_SETTINGS, DK_LIVE, DK_REC, DK_MIC, DK_DESKTOP, DK_SCENE, DK_NEXT_PAGE,
       DK_OV_SPAM, DK_OV_VIDEO, DK_OV_FOLLOW, DK_OV_SETTINGS };
typedef struct {
	char label[80];
	u32 color;
	int kind, arg;
	bool on;          // état actif (scène en cours, live, enregistrement)
	int x, y, w, h;   // position sur l'écran du bas
} DeckTile;

// Disposition : les scènes en haut (3 x 3), puis la rangée des overlays
// (stream.tsaef.fr), séparées des contrôles (barre du bas). « Live » est dans
// le coin en bas à droite, loin des onglets.
#define DECK_SLOTS 16
#define SCENE_TOP 36
#define SCENE_COLS 3
#define SCENE_ROWS 3
#define SCENE_GAP 4
#define SCENE_W ((BOT_W - SCENE_GAP * (SCENE_COLS + 1)) / SCENE_COLS)
#define SCENE_H 34
#define OV_TOP 151
#define OV_H 24
#define BAR_TOP 186
#define BAR_H (BOT_H - BAR_TOP - 4)
#define BAR_GAP 4
static int deck_page = 0;
static int pressed_deck = -1;
static u64 live_confirm_until = 0;

static void put(DeckTile *t, int *n, const char *label, u32 color, int kind, int arg, bool on, int x, int y,
                int w, int h)
{
	DeckTile *d = &t[(*n)++];
	snprintf(d->label, sizeof d->label, "%s", label);
	d->color = color;
	d->kind = kind;
	d->arg = arg;
	d->on = on;
	d->x = x;
	d->y = y;
	d->w = w;
	d->h = h;
}

static int build_deck(DeckTile *t)
{
	const ObsInfo *o = obs_info();
	int n = 0;
	if (o->state != OBS_READY) {
		put(t, &n, "Réglages\nOBS", COL_PURPLE, DK_SETTINGS, 0, false, 5, 27, TILE_W, TILE_H);
		return n;
	}
	// Scènes : 9 places, ou 8 + « suivantes » s'il y en a plus.
	int slots = SCENE_COLS * SCENE_ROWS;
	bool paged = o->scene_count > slots;
	int per_page = paged ? slots - 1 : slots;
	int pages = paged ? (o->scene_count + per_page - 1) / per_page : 1;
	if (deck_page >= pages)
		deck_page = 0;
	int k = 0;
	for (int i = deck_page * per_page; i < o->scene_count && k < per_page; i++, k++) {
		bool cur = !strcmp(o->scenes[i], o->current_scene);
		put(t, &n, o->scenes[i], cur ? COL_GREEN : COL_SCENE, DK_SCENE, i, cur,
		    SCENE_GAP + (k % SCENE_COLS) * (SCENE_W + SCENE_GAP), SCENE_TOP + (k / SCENE_COLS) * (SCENE_H + SCENE_GAP),
		    SCENE_W, SCENE_H);
	}
	if (paged) {
		char lbl[32];
		snprintf(lbl, sizeof lbl, "Scènes\n%d/%d >", deck_page + 1, pages);
		k = slots - 1;
		put(t, &n, lbl, COL_PURPLE, DK_NEXT_PAGE, 0, false, SCENE_GAP + (k % SCENE_COLS) * (SCENE_W + SCENE_GAP),
		    SCENE_TOP + (k / SCENE_COLS) * (SCENE_H + SCENE_GAP), SCENE_W, SCENE_H);
	}

	// Rangée des overlays : vidéos aléatoires, vidéo tout de suite, test du follow.
	const int bw = (BOT_W - BAR_GAP * 5) / 4;
	int x = BAR_GAP;
	OverlayState ovs = overlay_state();
	if (ovs == OV_OFF) {
		put(t, &n, "Overlays stream.tsaef.fr : à configurer", COL_TEAL, DK_OV_SETTINGS, 0, false, x, OV_TOP,
		    BOT_W - 2 * BAR_GAP, OV_H);
	} else {
		bool ok = ovs == OV_OK, on = overlay_spam_enabled();
		put(t, &n, !ok ? "Hors ligne" : on ? "Vidéos ON" : "Vidéos OFF", !ok ? COL_GRAY : on ? COL_TEAL : COL_GRAY,
		    ok ? DK_OV_SPAM : DK_OV_SETTINGS, 0, ok && on, x, OV_TOP, bw, OV_H);
		x += bw + BAR_GAP;
		put(t, &n, "Vidéo !", COL_TEAL, DK_OV_VIDEO, 0, false, x, OV_TOP, bw, OV_H);
		x += bw + BAR_GAP;
		put(t, &n, "Test follow", COL_TEAL, DK_OV_FOLLOW, 0, false, x, OV_TOP, bw, OV_H);
		x += bw + BAR_GAP;
		put(t, &n, "Réglages", COL_SCENE, DK_OV_SETTINGS, 0, false, x, OV_TOP, bw, OV_H);
	}

	// Barre de contrôles : micro, son du PC, enregistrement, live.
	x = BAR_GAP;
	if (o->has_mic)
		put(t, &n, o->mic_muted ? "Micro\ncoupé" : "Micro", o->mic_muted ? COL_GRAY : COL_BLUE, DK_MIC, 0, false, x,
		    BAR_TOP, bw, BAR_H);
	else
		put(t, &n, "Pas de\nmicro", COL_GRAY, -1, 0, false, x, BAR_TOP, bw, BAR_H);
	x += bw + BAR_GAP;
	if (o->has_desktop)
		put(t, &n, o->desktop_muted ? "Son PC\ncoupé" : "Son PC", o->desktop_muted ? COL_GRAY : COL_BLUE, DK_DESKTOP,
		    0, false, x, BAR_TOP, bw, BAR_H);
	else
		put(t, &n, "Pas de\nson PC", COL_GRAY, -1, 0, false, x, BAR_TOP, bw, BAR_H);
	x += bw + BAR_GAP;
	put(t, &n, o->recording ? "Arrêter\nl'enreg." : "Enreg.", o->recording ? COL_RED : COL_PINK, DK_REC, 0,
	    o->recording, x, BAR_TOP, bw, BAR_H);
	x += bw + BAR_GAP;
	bool confirm = osGetTime() < live_confirm_until;
	put(t, &n,
	    confirm ? "Confirmer" : (o->streaming ? "Arrêter\nle live" : "Lancer\nle live"),
	    confirm ? COL_RED : (o->streaming ? COL_RED : COL_GREEN), DK_LIVE, 0, o->streaming, x, BAR_TOP, bw, BAR_H);
	return n;
}

static int deck_tile_at(int px, int py)
{
	DeckTile t[DECK_SLOTS];
	int n = build_deck(t);
	for (int i = 0; i < n; i++)
		if (px >= t[i].x && px < t[i].x + t[i].w && py >= t[i].y && py < t[i].y + t[i].h)
			return i;
	return -1;
}

// Étiquette sur une ou deux lignes ; '\n' force la coupure, sinon on coupe au
// dernier espace qui tient, et on raccourcit ce qui dépasse.
static void fit(char *s, float maxw, float scale)
{
	while (*s && text_w(s, scale) > maxw) {
		size_t n = strlen(s);
		do
			n--;
		while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80);
		s[n] = 0;
	}
}

static void draw_label(const char *label, float x, float y, float w, float h, u32 color)
{
	const float sc = 0.45f, maxw = w - 6;
	char a[80], b[80] = "";
	snprintf(a, sizeof a, "%s", label);
	char *nl = strchr(a, '\n');
	if (nl) {
		*nl = 0;
		snprintf(b, sizeof b, "%s", nl + 1);
	} else if (text_w(a, sc) > maxw) {
		char *sp = NULL;
		for (char *c = a; *c; c++) {
			if (*c == ' ') {
				*c = 0;
				bool fits = text_w(a, sc) <= maxw;
				*c = ' ';
				if (!fits)
					break;
				sp = c;
			}
		}
		if (sp) {
			*sp = 0;
			snprintf(b, sizeof b, "%s", sp + 1);
		}
	}
	fit(a, maxw, sc);
	fit(b, maxw, sc);
	float cx = x + w / 2;
	if (b[0]) {
		draw_centered(a, cx, y + h / 2 - 13, sc, color);
		draw_centered(b, cx, y + h / 2, sc, color);
	} else {
		draw_centered(a, cx, y + h / 2 - 7, sc, color);
	}
}

static void draw_deck(void)
{
	DeckTile t[DECK_SLOTS];
	int n = build_deck(t);
	const ObsInfo *o = obs_info();
	if (o->state == OBS_READY) {
		draw_text("SCÈNES", 6, 23, 0.38f, COL_DIM);
		C2D_DrawRectSolid(6, BAR_TOP - 7, 0.1f, BOT_W - 12, 1, COL_GRAY);
	}
	for (int i = 0; i < n; i++) {
		u32 c = i == pressed_deck ? COL_TEXT : t[i].color;
		C2D_DrawRectSolid(t[i].x, t[i].y, 0.1f, t[i].w, t[i].h, c);
		if (t[i].on && t[i].kind != DK_SCENE)
			C2D_DrawCircleSolid(t[i].x + 7, t[i].y + 7, 0.2f, 3, COL_TEXT);  // en cours
		draw_label(t[i].label, t[i].x, t[i].y, t[i].w, t[i].h, i == pressed_deck ? COL_BG : COL_TEXT);
	}
	if (o->state != OBS_READY) {
		float y = 27 + TILE_H + 14;
		draw_text(o->status, 8, y, 0.45f, COL_TEXT);
		draw_text("Dans OBS : Outils > Paramètres du serveur WebSocket,", 8, y + 22, 0.42f, COL_DIM);
		draw_text("coche « Activer le serveur WebSocket », puis note", 8, y + 36, 0.42f, COL_DIM);
		draw_text("l'IP du PC, le port (4455) et le mot de passe.", 8, y + 50, 0.42f, COL_DIM);
		draw_text("Touche « Réglages OBS » pour les saisir.", 8, y + 70, 0.42f, COL_DIM);
	}
}

static bool ask_text(const char *hint, const char *initial, char *out, int outsz, bool optional);

static void obs_settings(void)
{
	char host[64], port[8], pass[128];
	if (!ask_text("IP du PC qui fait tourner OBS (ex. 192.168.1.20)", g_config.obs_host, host, sizeof host, false))
		return;
	snprintf(port, sizeof port, "%d", g_config.obs_port ? g_config.obs_port : 4455);
	SwkbdState kb;
	swkbdInit(&kb, SWKBD_TYPE_NUMPAD, 2, 5);
	swkbdSetHintText(&kb, "Port (4455 par défaut)");
	swkbdSetInitialText(&kb, port);
	if (swkbdInputText(&kb, port, sizeof port) != SWKBD_BUTTON_CONFIRM)
		return;
	swkbdInit(&kb, SWKBD_TYPE_NORMAL, 2, sizeof pass - 1);
	swkbdSetHintText(&kb, "Mot de passe du serveur WebSocket (vide si aucun)");
	swkbdSetPasswordMode(&kb, SWKBD_PASSWORD_HIDE_DELAY);
	swkbdSetInitialText(&kb, g_config.obs_password);
	if (swkbdInputText(&kb, pass, sizeof pass) != SWKBD_BUTTON_CONFIRM)
		return;
	snprintf(g_config.obs_host, sizeof g_config.obs_host, "%s", host);
	g_config.obs_port = atoi(port) > 0 ? atoi(port) : 4455;
	snprintf(g_config.obs_password, sizeof g_config.obs_password, "%s", pass);
	config_save();
	obs_start();
}

static void overlay_settings(void)
{
	char url[96], pass[96];
	if (!ask_text("Adresse du serveur d'overlays", g_config.overlay_url[0] ? g_config.overlay_url : "https://stream.tsaef.fr",
	              url, sizeof url, false))
		return;
	SwkbdState kb;
	swkbdInit(&kb, SWKBD_TYPE_NORMAL, 2, sizeof pass - 1);
	swkbdSetHintText(&kb, "Mot de passe de la page /admin");
	swkbdSetPasswordMode(&kb, SWKBD_PASSWORD_HIDE_DELAY);
	swkbdSetInitialText(&kb, g_config.overlay_password);
	if (swkbdInputText(&kb, pass, sizeof pass) != SWKBD_BUTTON_CONFIRM)
		return;
	snprintf(g_config.overlay_url, sizeof g_config.overlay_url, "%s", url);
	snprintf(g_config.overlay_password, sizeof g_config.overlay_password, "%s", pass);
	config_save();
	overlay_restart();
}

static void overlay_cmd(OverlayAction a)
{
	if (!overlay_action(a))
		show_toast("Patiente, une commande est en cours...");
}

static void on_deck_tile(int i)
{
	DeckTile t[DECK_SLOTS];
	int n = build_deck(t);
	if (i >= n)
		return;
	const ObsInfo *o = obs_info();
	switch (t[i].kind) {
	case DK_SETTINGS:
		obs_settings();
		break;
	case DK_LIVE:
		// Double appui : on ne lance pas (ni n'arrête) un live par accident.
		if (osGetTime() < live_confirm_until) {
			live_confirm_until = 0;
			obs_toggle_stream();
			show_toast(o->streaming ? "Arrêt du live..." : "Lancement du live...");
		} else {
			live_confirm_until = osGetTime() + 3000;
		}
		break;
	case DK_REC:
		obs_toggle_record();
		break;
	case DK_MIC:
		obs_toggle_mute(o->mic_name);
		break;
	case DK_DESKTOP:
		obs_toggle_mute(o->desktop_name);
		break;
	case DK_SCENE:
		obs_set_scene(o->scenes[t[i].arg]);
		break;
	case DK_NEXT_PAGE:
		deck_page++;
		break;
	case DK_OV_SPAM:
		overlay_cmd(OVA_SPAM_TOGGLE);
		break;
	case DK_OV_VIDEO:
		overlay_cmd(OVA_RANDOM_VIDEO);
		break;
	case DK_OV_FOLLOW:
		overlay_cmd(OVA_TEST_FOLLOW);
		break;
	case DK_OV_SETTINGS:
		overlay_settings();
		break;
	}
}

// En-tête de l'écran du bas : onglets Twitch / Deck
#define TAB_W 70
static int tab_at(int px, int py)
{
	if (py >= GRID_TOP)
		return -1;
	if (px < TAB_W)
		return MODE_TWITCH;
	if (px < TAB_W * 2)
		return MODE_DECK;
	return -1;
}

static void draw_bottom(void)
{
	C2D_DrawRectSolid(0, 0, 0, BOT_W, GRID_TOP, COL_HEADER);
	for (int m = 0; m < 2; m++) {
		bool act = ui_mode == m;
		if (act)
			C2D_DrawRectSolid(m * TAB_W, 0, 0.05f, TAB_W, GRID_TOP, m == MODE_DECK ? COL_GREEN : COL_PURPLE);
		draw_centered(m == MODE_TWITCH ? "TWITCH" : "DECK", m * TAB_W + TAB_W / 2.0f, 4, 0.5f,
		              act ? COL_TEXT : COL_DIM);
	}
	char who[80];
	TwitchState ts = twitch_state();
	if (ui_mode == MODE_DECK) {
		const ObsInfo *o = obs_info();
		snprintf(who, sizeof who, "%s", o->state == OBS_READY ? "OBS connecté (régler)"
		                                : o->state == OBS_OFF ? "OBS non configuré" : "OBS hors ligne");
	} else if (ts == TW_LOGGED_IN) {
		char login[64];
		twitch_login_name(login, sizeof login);
		snprintf(who, sizeof who, "%s%s", twitch_busy() ? "... " : "", login);
	} else {
		snprintf(who, sizeof who, "%s", ts == TW_CHECKING ? "vérification..." : "non connecté");
	}
	draw_text(who, BOT_W - 6 - text_w(who, 0.42f), 6, 0.42f, COL_DIM);
	ChatModes modes = twitch_modes();

	bool panel = mod.open || cat.count > 0 || ui_mode == MODE_DECK;
	if (ui_mode == MODE_DECK)
		draw_deck();
	else if (mod.open)
		draw_mod_panel(pressed_mod);
	else if (cat.count > 0)
		draw_cat_panel();
	for (int i = 0; i < TILE_COUNT && !panel; i++) {
		int x, y;
		tile_rect(i, &x, &y);
		u32 c = tiles[i].color;
		if (i == pressed_tile)
			c = C2D_Color32(0xFF, 0xFF, 0xFF, 0xFF);
		if (ts != TW_LOGGED_IN && i != ACT_LOGIN)
			c = (c & 0x00FFFFFF) | 0x80000000;  // grisé tant qu'on n'est pas connecté
		C2D_DrawRectSolid(x, y, 0.1f, TILE_W, TILE_H, c);
		// Pastille « ON » pour les modes actifs
		bool on = modes.known && ((i == ACT_EMOTE && modes.emote) || (i == ACT_FOLLOWERS && modes.followers) ||
		                          (i == ACT_SUBS && modes.subs) || (i == ACT_SLOW && modes.slow) ||
		                          (i == ACT_SHIELD && modes.shield));
		if (on) {
			C2D_DrawRectSolid(x + TILE_W - 22, y + 2, 0.2f, 20, 10, COL_TEXT);
			draw_text("ON", x + TILE_W - 19, y + 1, 0.35f, COL_BG);
		}
		// Étiquette centrée sur deux lignes
		char buf[64];
		snprintf(buf, sizeof buf, "%s",
		         i == ACT_LOGIN && ts == TW_LOGGED_IN ? "Se\ndéconnecter" : tiles[i].label);
		char *second = strchr(buf, '\n');
		u32 tc = i == pressed_tile ? COL_BG : COL_TEXT;
		float cx = x + TILE_W / 2.0f;
		if (second) {
			*second++ = 0;
			draw_centered(buf, cx, y + TILE_H / 2.0f - 13, 0.45f, tc);
			draw_centered(second, cx, y + TILE_H / 2.0f + 0, 0.45f, tc);
		} else {
			draw_centered(buf, cx, y + TILE_H / 2.0f - 7, 0.45f, tc);
		}
	}

	if (ts == TW_WAIT_CODE && ui_mode == MODE_TWITCH) {
		char code[32];
		twitch_user_code(code, sizeof code);
		C2D_DrawRectSolid(0, GRID_TOP, 0.7f, BOT_W, BOT_H - GRID_TOP, C2D_Color32(0x18, 0x18, 0x1B, 0xF0));
		text_z = 0.75f;
		draw_centered("Connexion à Twitch", BOT_W / 2.0f, GRID_TOP + 14, 0.6f, COL_TEXT);
		draw_centered("Sur ton téléphone ou ton PC, va sur", BOT_W / 2.0f, GRID_TOP + 48, 0.45f, COL_DIM);
		draw_centered("twitch.tv/activate", BOT_W / 2.0f, GRID_TOP + 64, 0.6f, COL_PURPLE);
		draw_centered("et saisis le code :", BOT_W / 2.0f, GRID_TOP + 92, 0.45f, COL_DIM);
		draw_centered(code, BOT_W / 2.0f, GRID_TOP + 112, 1.0f, COL_TEXT);
		draw_centered("La 3DS attend ta validation...", BOT_W / 2.0f, GRID_TOP + 170, 0.42f, COL_DIM);
		text_z = 0.5f;
	}

	if (osGetTime() < toast_until) {
		C2D_DrawRectSolid(10, BOT_H - 34, 0.8f, BOT_W - 20, 28, C2D_Color32(0, 0, 0, 0xE0));
		text_z = 0.9f;
		draw_centered(toast, BOT_W / 2.0f, BOT_H - 28, 0.45f, COL_TEXT);
		text_z = 0.5f;
	}
}

static bool ask_text(const char *hint, const char *initial, char *out, int outsz, bool optional)
{
	SwkbdState kb;
	swkbdInit(&kb, SWKBD_TYPE_NORMAL, 2, outsz - 1);
	swkbdSetHintText(&kb, hint);
	if (initial)
		swkbdSetInitialText(&kb, initial);
	if (!optional)
		swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
	return swkbdInputText(&kb, out, outsz) == SWKBD_BUTTON_CONFIRM;
}

static void on_tile(int i)
{
	TwitchState ts = twitch_state();
	if (i != ACT_LOGIN && ts != TW_LOGGED_IN) {
		show_toast(ts == TW_WAIT_CODE ? "Saisis d'abord le code sur twitch.tv/activate"
		                              : "Connecte-toi d'abord (tuile « Connexion Twitch »)");
		return;
	}
	if (twitch_busy()) {
		show_toast("Patiente, une action est en cours...");
		return;
	}
	char a1[160] = "", a2[160] = "", a3[160] = "";
	switch (i) {
	case ACT_EDIT_INFO:
		if (!ask_text("Nouveau titre (vide = inchangé)", NULL, a1, 140, true))
			return;
		if (!ask_text("Catégorie à chercher (vide = inchangée)", NULL, a2, 100, true))
			return;
		if (a2[0]) {
			// On cherche d'abord ; le titre partira avec la catégorie choisie.
			snprintf(cat.title, sizeof cat.title, "%s", a1);
			if (twitch_action(ACT_SEARCH_CATEGORY, a2, NULL, NULL))
				show_toast("Recherche de la catégorie...");
			return;
		}
		if (!a1[0])
			return;
		break;
	case ACT_POLL:
		if (!ask_text("Question du sondage", NULL, a1, 60, false) ||
		    !ask_text("Choix 1", "Oui", a2, 25, false) || !ask_text("Choix 2", "Non", a3, 25, false))
			return;
		break;
	case ACT_RAID:
		if (!ask_text("Chaîne à raider", NULL, a1, 40, false))
			return;
		break;
	default:
		break;
	}
	if (twitch_action((TwitchAction)i, a1, a2, a3))
		show_toast(i == ACT_LOGIN ? (ts == TW_LOGGED_IN ? "Déconnexion..." : "Demande du code...")
		                          : "Envoi...");
}

// --- Choix de la chaîne ---------------------------------------------------------------

static bool ask_channel(void)
{
	SwkbdState kb;
	char out[64];
	swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, sizeof g_config.channel - 1);
	swkbdSetHintText(&kb, "Nom de la chaîne Twitch");
	swkbdSetInitialText(&kb, g_config.channel);
	swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
	if (swkbdInputText(&kb, out, sizeof out) != SWKBD_BUTTON_CONFIRM)
		return false;
	// On garde le login seul (lettres, chiffres, _), en minuscules.
	char *src = out;
	const char *slash = strrchr(out, '/');
	if (slash)
		src = (char *)slash + 1;
	size_t n = 0;
	for (char *c = src; *c && n + 1 < sizeof g_config.channel; c++) {
		char ch = *c;
		if (ch >= 'A' && ch <= 'Z')
			ch += 'a' - 'A';
		if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')
			g_config.channel[n++] = ch;
	}
	g_config.channel[n] = 0;
	config_save();
	return n > 0;
}

// --- Journal réseau -------------------------------------------------------------------

// Demande « mkxp3ds? » (même protocole que l'outil de mkxp-z-3ds) en diffusion sur le port UDP 17492 ; le script de test
// répond, ce qui donne l'adresse du PC. ~1,5 s au plus si personne ne répond.
static void find_log_host(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return;
	int yes = 1;
	setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
	struct sockaddr_in bc = { 0 };
	bc.sin_family = AF_INET;
	bc.sin_port = htons(17492);
	bc.sin_addr.s_addr = htonl(INADDR_BROADCAST);
	for (int i = 0; i < 6 && !__3dslink_host.s_addr; i++) {
		sendto(fd, "mkxp3ds?", 8, 0, (struct sockaddr *)&bc, sizeof bc);
		struct pollfd pfd = { fd, POLLIN, 0 };
		if (poll(&pfd, 1, 250) > 0) {
			char buf[16];
			struct sockaddr_in from;
			socklen_t len = sizeof from;
			int n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &len);
			if (n >= 8 && !memcmp(buf, "mkxp3ds!", 8))
				__3dslink_host = from.sin_addr;
		}
	}
	close(fd);
}

// --- Programme principal -------------------------------------------------------------

int main(void)
{
	gfxInitDefault();
	C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
	C2D_Init(C2D_DEFAULT_MAX_OBJECTS * 2);
	C2D_Prepare();
	osSetSpeedupEnable(true);
	fontEnsureMapped();
	srand(osGetTime());

	C3D_RenderTarget *top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
	C3D_RenderTarget *bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
	textbuf = C2D_TextBufNew(8192);

	u32 *soc_buf = memalign(0x1000, SOC_BUFFER_SIZE);
	bool net_ok = soc_buf && R_SUCCEEDED(socInit(soc_buf, SOC_BUFFER_SIZE));
	// Journal vers le PC (tools/3ds-test.py) : adresse donnée par 3dslink (.3dsx),
	// ou trouvée par diffusion UDP (.cia lancé depuis le menu HOME).
	if (net_ok && !__3dslink_host.s_addr)
		find_log_host();
	if (net_ok && __3dslink_host.s_addr)
		link3dsConnectToHost(true, true);
	printf("Twitch 3DS %s\n", BUILD_ID);

	chat_init();
	config_load();
	if (net_ok) {
		twitch_init();
		overlay_init();
		overlay_restart();
	}
	if (!g_config.channel[0] && !g_config.access_token[0])
		ask_channel();
	if (net_ok && g_config.obs_host[0])
		obs_start();
	if (net_ok)
		irc_start(g_config.channel);
	else
		chat_system("Réseau indisponible (socInit).", COL_RED);

	while (aptMainLoop()) {
		hidScanInput();
		u32 down = hidKeysDown(), held = hidKeysHeld(), up = hidKeysUp();
		if (down & KEY_START)
			break;
		if (down & KEY_SELECT) {
			if (ask_channel() && net_ok)
				irc_start(g_config.channel);
		}
		// Croix haut/bas : sélectionner un message ; stick : faire défiler le chat
		// (répétition quand on maintient).
		static int repeat = 0;
		if (!mod.open && (held & (KEY_DUP | KEY_DDOWN | KEY_CPAD_UP | KEY_CPAD_DOWN))) {
			if (repeat == 0 || (repeat > 15 && repeat % 3 == 0)) {
				if (held & KEY_DUP)
					select_step(-1);
				else if (held & KEY_DDOWN)
					select_step(+1);
				else if (held & KEY_CPAD_UP)
					scroll++;
				else if (scroll > 0)
					scroll--;
			}
			repeat++;
		} else {
			repeat = 0;
		}
		if (down & KEY_R) {
			scroll = 0;
			sel = 0;
		}
		if (down & KEY_L)
			ui_mode = ui_mode == MODE_TWITCH ? MODE_DECK : MODE_TWITCH;
		if ((down & KEY_A) && sel && !mod.open) {
			if (twitch_state() != TW_LOGGED_IN)
				show_toast("Connecte-toi d'abord pour modérer");
			else if (!twitch_can_moderate())
				show_toast("Déconnecte-toi puis reconnecte-toi pour autoriser la modération");
			else
				open_mod_panel();
		}
		if (down & KEY_B) {
			if (cat.count > 0)
				cat.count = 0;
			else if (mod.open)
				mod.open = false;
			else
				sel = 0;
		}

		// Écran tactile : une tuile s'active au relâchement, si le doigt est resté dessus.
		touchPosition tp;
		static int last_x, last_y;
		if (held & KEY_TOUCH) {
			hidTouchRead(&tp);
			last_x = tp.px;
			last_y = tp.py;
			if ((down & KEY_TOUCH) && tab_at(tp.px, tp.py) >= 0) {
				ui_mode = tab_at(tp.px, tp.py);
			} else if ((down & KEY_TOUCH) && ui_mode == MODE_DECK && tp.py < GRID_TOP && tp.px > BOT_W - 110) {
				obs_settings();  // « OBS connecté » en haut à droite : changer les réglages
			} else if (ui_mode == MODE_DECK) {
				if (down & KEY_TOUCH)
					pressed_deck = deck_tile_at(tp.px, tp.py);
				else if (pressed_deck >= 0 && deck_tile_at(tp.px, tp.py) != pressed_deck)
					pressed_deck = -1;
			} else if (cat.count > 0 && !mod.open) {
				if (down & KEY_TOUCH)
					pressed_cat = cat_row_at(tp.px, tp.py);
				else if (pressed_cat >= 0 && cat_row_at(tp.px, tp.py) != pressed_cat)
					pressed_cat = -1;
			} else if (mod.open) {
				if (down & KEY_TOUCH)
					pressed_mod = mod_button_at(tp.px, tp.py);
				else if (pressed_mod >= 0 && mod_button_at(tp.px, tp.py) != pressed_mod)
					pressed_mod = -1;
			} else if (down & KEY_TOUCH) {
				pressed_tile = tile_at(tp.px, tp.py);
			} else if (pressed_tile >= 0 && tile_at(tp.px, tp.py) != pressed_tile) {
				pressed_tile = -1;
			}
		}
		if ((up & KEY_TOUCH) && pressed_deck >= 0) {
			if (ui_mode == MODE_DECK && deck_tile_at(last_x, last_y) == pressed_deck)
				on_deck_tile(pressed_deck);
			pressed_deck = -1;
		}
		if ((up & KEY_TOUCH) && pressed_tile >= 0) {
			if (tile_at(last_x, last_y) == pressed_tile)
				on_tile(pressed_tile);
			pressed_tile = -1;
		}
		if ((up & KEY_TOUCH) && pressed_cat >= 0) {
			if (cat.count > 0 && cat_row_at(last_x, last_y) == pressed_cat)
				on_cat_row(pressed_cat);
			pressed_cat = -1;
		}
		if ((up & KEY_TOUCH) && pressed_mod >= 0) {
			if (mod.open && mod_button_at(last_x, last_y) == pressed_mod)
				on_mod_button(pressed_mod);
			pressed_mod = -1;
		}

		if (net_ok) {
			irc_poll();
			obs_poll();
		}
		char msg[160];
		if (twitch_take_message(msg, sizeof msg))
			show_toast(msg);
		if (overlay_take_message(msg, sizeof msg))
			show_toast(msg);
		int nc = twitch_take_categories(cat.ids, cat.names, CAT_MAX);
		if (nc > 0) {
			cat.count = nc;
			mod.open = false;
		}
		if (twitch_take_just_logged_in() && net_ok) {
			// Première connexion sans chaîne choisie : on affiche son propre chat.
			char login[64];
			twitch_login_name(login, sizeof login);
			if (!g_config.channel[0] || strcmp(g_config.channel, login)) {
				snprintf(g_config.channel, sizeof g_config.channel, "%s", login);
				config_save();
				irc_start(g_config.channel);
			}
		}

		C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
		C2D_TextBufClear(textbuf);
		C2D_TargetClear(top, COL_BG);
		C2D_SceneBegin(top);
		draw_top();
		C2D_TargetClear(bot, COL_BG);
		C2D_SceneBegin(bot);
		draw_bottom();
		C3D_FrameEnd(0);
	}

	irc_stop();
	obs_stop();
	if (net_ok) {
		twitch_exit();
		overlay_exit();
		socExit();
	}
	C2D_TextBufDelete(textbuf);
	C2D_Fini();
	C3D_Fini();
	gfxExit();
	return 0;
}

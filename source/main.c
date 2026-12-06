// Twitch 3DS — gestionnaire de stream Twitch pour (New) 3DS.
//
// Écran du haut : chat de la chaîne en direct.
// Écran du bas  : actions rapides (comme le gestionnaire de stream de l'appli
//                 mobile Twitch) ; elles demanderont la connexion au compte.
//
// Commandes : croix haut/bas = faire défiler le chat, SELECT = changer de
// chaîne, START = quitter.

#include <3ds.h>
#include <citro2d.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chat.h"
#include "config.h"
#include "irc.h"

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

static C2D_TextBuf textbuf;
static int scroll = 0;  // lignes remontées depuis le bas du chat

// --- Texte ---------------------------------------------------------------------

static float draw_text(const char *s, float x, float y, float scale, u32 color)
{
	if (!s || !*s)
		return 0;
	C2D_Text t;
	C2D_TextParse(&t, textbuf, s);
	C2D_TextOptimize(&t);
	C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f, scale, scale, color);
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

	int n = chat_count();
	int visible = (int)((TOP_H - HEADER_H - 4) / CHAT_LINE_H);
	int max_scroll = n > visible ? n - visible : 0;
	if (scroll > max_scroll)
		scroll = max_scroll;
	int last = n - 1 - scroll;
	float y = TOP_H - CHAT_LINE_H - 2;
	for (int i = last; i >= 0 && y >= HEADER_H; i--, y -= CHAT_LINE_H) {
		const ChatLine *l = chat_get(i);
		float x = 4;
		x += draw_text(l->badge, x, y, CHAT_TEXT_SCALE, l->badge_color);
		x += draw_text(l->name, x, y, CHAT_TEXT_SCALE, l->name_color);
		draw_text(l->text, x, y, CHAT_TEXT_SCALE, l->text_color);
	}
	if (scroll > 0) {
		C2D_DrawRectSolid(120, TOP_H - 18, 0.6f, 160, 16, COL_PURPLE);
		draw_centered("Plus de messages en bas", 200, TOP_H - 17, 0.45f, COL_TEXT);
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
static char toast[128];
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
	toast_until = osGetTime() + 2500;
}

static void draw_bottom(void)
{
	C2D_DrawRectSolid(0, 0, 0, BOT_W, GRID_TOP, COL_HEADER);
	draw_text("ACTIONS RAPIDES", 6, 4, 0.5f, COL_TEXT);
	draw_text("non connecté", BOT_W - 6 - text_w("non connecté", 0.42f), 6, 0.42f, COL_DIM);

	for (int i = 0; i < TILE_COUNT; i++) {
		int x, y;
		tile_rect(i, &x, &y);
		u32 c = tiles[i].color;
		if (i == pressed_tile)
			c = C2D_Color32(0xFF, 0xFF, 0xFF, 0xFF);
		C2D_DrawRectSolid(x, y, 0.1f, TILE_W, TILE_H, c);
		// Étiquette centrée sur deux lignes
		char buf[64];
		snprintf(buf, sizeof buf, "%s", tiles[i].label);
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

	if (osGetTime() < toast_until) {
		C2D_DrawRectSolid(10, BOT_H - 34, 0.8f, BOT_W - 20, 28, C2D_Color32(0, 0, 0, 0xE0));
		draw_centered(toast, BOT_W / 2.0f, BOT_H - 28, 0.45f, COL_TEXT);
	}
}

static void on_tile(int i)
{
	char msg[128];
	snprintf(msg, sizeof msg, "%s : connexion Twitch bientôt disponible", tiles[i].todo);
	show_toast(msg);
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
	// Lancé par 3dslink (tools/3ds-test.py) : stdout/stderr envoyés au PC.
	if (net_ok && __3dslink_host.s_addr)
		link3dsConnectToHost(true, true);
	printf("Twitch 3DS %s\n", BUILD_ID);

	chat_init();
	config_load();
	if (!g_config.channel[0])
		ask_channel();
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
		// Défilement du chat (répétition quand on maintient)
		static int repeat = 0;
		if (held & (KEY_UP | KEY_DOWN | KEY_CPAD_UP | KEY_CPAD_DOWN)) {
			if (repeat == 0 || (repeat > 15 && repeat % 3 == 0)) {
				if (held & (KEY_UP | KEY_CPAD_UP))
					scroll++;
				else if (scroll > 0)
					scroll--;
			}
			repeat++;
		} else {
			repeat = 0;
		}
		if (down & KEY_R)
			scroll = 0;

		// Écran tactile : une tuile s'active au relâchement, si le doigt est resté dessus.
		touchPosition tp;
		static int last_x, last_y;
		if (held & KEY_TOUCH) {
			hidTouchRead(&tp);
			last_x = tp.px;
			last_y = tp.py;
			if (down & KEY_TOUCH)
				pressed_tile = tile_at(tp.px, tp.py);
			else if (pressed_tile >= 0 && tile_at(tp.px, tp.py) != pressed_tile)
				pressed_tile = -1;
		}
		if ((up & KEY_TOUCH) && pressed_tile >= 0) {
			if (tile_at(last_x, last_y) == pressed_tile)
				on_tile(pressed_tile);
			pressed_tile = -1;
		}

		if (net_ok)
			irc_poll();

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
	if (net_ok)
		socExit();
	C2D_TextBufDelete(textbuf);
	C2D_Fini();
	C3D_Fini();
	gfxExit();
	return 0;
}

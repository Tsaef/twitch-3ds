#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define CONFIG_DIR "sdmc:/3ds/twitch-3ds"
#define CONFIG_PATH CONFIG_DIR "/config.ini"

Config g_config;

static void trim(char *s)
{
	size_t n = strlen(s);
	while (n && isspace((unsigned char)s[n - 1]))
		s[--n] = 0;
	size_t i = 0;
	while (s[i] && isspace((unsigned char)s[i]))
		i++;
	memmove(s, s + i, strlen(s + i) + 1);
}

void config_load(void)
{
	memset(&g_config, 0, sizeof g_config);
	FILE *f = fopen(CONFIG_PATH, "r");
	if (!f)
		return;
	char line[256];
	while (fgets(line, sizeof line, f)) {
		char *eq = strchr(line, '=');
		if (!eq || line[0] == '#' || line[0] == ';')
			continue;
		*eq = 0;
		char *key = line, *val = eq + 1;
		trim(key);
		trim(val);
		if (!strcmp(key, "channel"))
			snprintf(g_config.channel, sizeof g_config.channel, "%s", val);
	}
	fclose(f);
}

bool config_save(void)
{
	mkdir("sdmc:/3ds", 0777);
	mkdir(CONFIG_DIR, 0777);
	FILE *f = fopen(CONFIG_PATH, "w");
	if (!f)
		return false;
	fprintf(f, "# Twitch 3DS\nchannel=%s\n", g_config.channel);
	fclose(f);
	return true;
}

#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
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
		else if (!strcmp(key, "access_token"))
			snprintf(g_config.access_token, sizeof g_config.access_token, "%s", val);
		else if (!strcmp(key, "refresh_token"))
			snprintf(g_config.refresh_token, sizeof g_config.refresh_token, "%s", val);
		else if (!strcmp(key, "user_id"))
			snprintf(g_config.user_id, sizeof g_config.user_id, "%s", val);
		else if (!strcmp(key, "obs_host"))
			snprintf(g_config.obs_host, sizeof g_config.obs_host, "%s", val);
		else if (!strcmp(key, "obs_port"))
			g_config.obs_port = atoi(val);
		else if (!strcmp(key, "obs_password"))
			snprintf(g_config.obs_password, sizeof g_config.obs_password, "%s", val);
		else if (!strcmp(key, "overlay_url"))
			snprintf(g_config.overlay_url, sizeof g_config.overlay_url, "%s", val);
		else if (!strcmp(key, "overlay_password"))
			snprintf(g_config.overlay_password, sizeof g_config.overlay_password, "%s", val);
		else if (!strcmp(key, "scopes_v"))
			g_config.scopes_v = atoi(val);
		else if (!strcmp(key, "login"))
			snprintf(g_config.login, sizeof g_config.login, "%s", val);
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
	// Jetons du compte Twitch : ne partage pas ce fichier.
	fprintf(f, "access_token=%s\nrefresh_token=%s\nuser_id=%s\nlogin=%s\nscopes_v=%d\n",
	        g_config.access_token, g_config.refresh_token, g_config.user_id, g_config.login,
	        g_config.scopes_v);
	fprintf(f, "obs_host=%s\nobs_port=%d\nobs_password=%s\n", g_config.obs_host,
	        g_config.obs_port ? g_config.obs_port : 4455, g_config.obs_password);
	fprintf(f, "overlay_url=%s\noverlay_password=%s\n", g_config.overlay_url, g_config.overlay_password);
	fclose(f);
	return true;
}

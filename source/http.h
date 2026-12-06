#pragma once

#include <stddef.h>

// Requêtes HTTPS (libcurl + mbedTLS, certificats racine embarqués).

typedef struct {
	long status;     // code HTTP (0 si la requête n'a pas abouti)
	char *body;      // réponse (terminée par 0), à libérer avec http_free
	size_t len;
	char error[128]; // message d'erreur réseau éventuel
} HttpResponse;

void http_global_init(void);
// headers : tableau terminé par NULL ("Nom: valeur"). body peut être NULL.
void http_request(const char *method, const char *url, const char *const *headers, const char *body,
                  HttpResponse *out);
void http_free(HttpResponse *r);

// Encodage pour application/x-www-form-urlencoded et les paramètres d'URL.
void url_encode(const char *in, char *out, size_t outsz);

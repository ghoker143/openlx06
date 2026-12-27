#pragma once
/* Minimal blocking HTTPS client (OpenSSL, system CA bundle): one request per connection. */

/* method "GET" or "POST" (body is sent as application/x-www-form-urlencoded); returns the HTTP status and
 * the body in *resp (NUL-terminated, malloc'd), or -1 with *resp NULL on a transport error. */
int https_request(const char *method, const char *url, const char *body, const char *user_agent, const char *cookie, char **resp,
		  int timeout_ms);

#pragma once
/* POST one alert list (body) to the speech cloud; 0 on HTTP 200. what: "alarm" / "timer" for the log. */
int report_post(const char *config, const char *what, const char *body);

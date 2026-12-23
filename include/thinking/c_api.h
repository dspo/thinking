#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct thinking_host;

const char *thinking_version(void);
void thinking_free(char *s);

int thinking_host_new(const char *options_json, thinking_host **out, char **err_json);
void thinking_host_free(thinking_host *host);
int thinking_host_submit(thinking_host *host, const char *command_json, char **out_json,
                         char **err_json);
int thinking_host_poll(thinking_host *host, int max_events, int timeout_ms, char **out_json,
                       char **err_json);
int thinking_host_query(thinking_host *host, const char *query_json, char **out_json,
                        char **err_json);

#ifdef __cplusplus
}
#endif

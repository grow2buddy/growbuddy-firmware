#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void gb_net_start(void);
void gb_net_select_child(int index);
void gb_net_refresh_now(void);
void gb_net_request_voice(const char *text);
int gb_net_bridge_age_sec(void);

#ifdef __cplusplus
}
#endif
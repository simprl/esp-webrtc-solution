#pragma once

#include "esp_peer_signaling.h"

#ifdef __cplusplus
extern "C" {
#endif

const esp_peer_signaling_impl_t *esp_signaling_get_server_ws_impl(void);

#ifdef __cplusplus
}
#endif

/* General settings

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief  Board name setting refer to `codec_board` README.md for more details
 */
#if CONFIG_IDF_TARGET_ESP32P4
#define TEST_BOARD_NAME "WAVESHARE_P4_OV5647"
#else
#define TEST_BOARD_NAME "S3_Korvo_V2"
#endif

/**
 * @brief  Video resolution settings
 */
#if CONFIG_IDF_TARGET_ESP32P4
#define VIDEO_WIDTH  800
#define VIDEO_HEIGHT 640
#define VIDEO_FPS    15
#else
#define VIDEO_WIDTH  320
#define VIDEO_HEIGHT 240
#define VIDEO_FPS    10
#endif

/**
 * @brief  Set for wifi ssid
 */
#define WIFI_SSID "YOUR_WIFI_SSID"

/**
 * @brief  Set for wifi password
 */
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

/**
 * @brief  WHIP server URL
 */
#define WHIP_SERVER "http://91.231.182.91:8889/robotcam/whip"

/**
 * @brief  WHIP server access token
 */
#define WHIP_TOKEN NULL

/**
 * @brief  STUN server used for ICE candidate gathering.
 */
#define WEBRTC_STUN_SERVER "stun:stun.l.google.com:19302"

/**
 * @brief  ICE-lite is intentionally disabled.
 *
 * This device is usually behind Wi-Fi/LTE NAT, so it must run full ICE.
 * ICE-lite is only suitable for publicly reachable server-like peers.
 */

/**
 * @brief  Use opus encoder
 */
/* Video-only baseline for first MediaMTX ingest test */

#ifdef __cplusplus
}
#endif

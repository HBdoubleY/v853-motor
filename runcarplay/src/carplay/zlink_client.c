/**
 * Zlink client: init, register callbacks, feed H264 to carplay_display.
 * Run zlink_client_run() in a dedicated thread.
 */
#ifdef ENABLE_CARPLAY

#include "zlink_client.h"
#include "carplay_display.h"
#include "libzlink.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LINK_TYPE_CARPLAY       2
#define LINK_TYPE_ANDROIDAUTO   3

/* Minimal view of g_sys_Data (defined in lvgl) - first member is linktype */
extern struct { int linktype; } g_sys_Data;

static LIBZLINK_HANDLE g_handle;

static int link_type_from_phone_type(enum PHONE_TYPE phone_type)
{
	switch (phone_type) {
	case CARPLAY_WIRED:
	case CARPLAY_WIRELESS:
		return LINK_TYPE_CARPLAY;
	case AA_WIRED:
	case AA_WIRELESS:
		return LINK_TYPE_ANDROIDAUTO;
	default:
		return 0;
	}
}

static void session_init(void)
{
	struct SESSION_DATA *session_data = (struct SESSION_DATA *)malloc(sizeof(struct SESSION_DATA));
	if (!session_data)
		return;
	memset(session_data, 0, sizeof(struct SESSION_DATA));
	session_data->width = 1280;
	session_data->height = 720;
	session_data->width_margin = 0;
	session_data->height_margin = 0;
	session_data->fps = 30;
	session_data->density = 120;
	session_data->is_right_hand = 0;
	session_data->is_night_mode = 0;
	session_data->apple_wired = APPLE_WIRED_LINK_NONE;
	session_data->apple_wireless = CARPLAY_WIRELESS_MODE;
	session_data->android_wired = ANDROID_WIRED_LINK_NONE;
	session_data->android_wireless = AA_WIRELESS_MODE;
	session_data->cp_icon_path = "/data/cp_icon.png";
	session_data->is_use_phone_audio = 0;
	session_data->platform_id = "zlink";
	session_data->vendor_name = "v853";
	session_data->is_force_usb_host = 0;
	session_data->mfi_bus_num = -1;
	session_data->otg_bus_num = -1;

	libzlink_init_session_2(session_data);
	free(session_data);
}

static int video_data_cb(char *data, int len, struct VIDEO_SCREEN_INFO *info, void *user_data)
{
	(void)info;
	(void)user_data;
	if (data && len > 0)
		carplay_display_feed_h264(data, len);
	return 0;
}

static int session_state_cb(enum LIBZLINK_SESSION_STATE session_state, enum PHONE_TYPE phone_type, void *user_data)
{
	(void)user_data;
	if (session_state == SESSION_WAIT_INIT) {
		session_init();
	} else if (session_state == SESSION_STARTED) {
		int link_type = link_type_from_phone_type(phone_type);
		if (link_type)
			g_sys_Data.linktype = link_type;
		libzlink_video_focus(0);
	}
	return 0;
}

static int request_wifi_info_cb(void *user_data)
{
	(void)user_data;
	/* Use default AP info; app can override via config. */
	libzlink_wifi_info2("carplay_037b", "88888888", "192.168.1.1", 36, "wlan0");
	return 0;
}

static int main_audio_start_cb(enum ZLINK_MEDIA_TYPE media_type, void *user_data) { (void)media_type; (void)user_data; return 0; }
static int main_audio_data_cb(char *data, int len, enum ZLINK_MEDIA_TYPE media_type, int sample, int channels, int bits, void *user_data) { (void)data; (void)len; (void)media_type; (void)sample; (void)channels; (void)bits; (void)user_data; return 0; }
static int main_audio_stop_cb(enum ZLINK_MEDIA_TYPE media_type, void *user_data) { (void)media_type; (void)user_data; return 0; }
static int video_focus_cb(int is_hu_focus_on, void *user_data) { (void)is_hu_focus_on; (void)user_data; return 0; }
static int audio_focus_cb(int is_hu_focus_on, void *user_data) { (void)is_hu_focus_on; (void)user_data; return 0; }
static int request_p2p_cb(void *user_data) { (void)user_data; return 0; }
static int mic_start_cb(enum ZLINK_MEDIA_TYPE media_type, int sample, int channels, int bits, void *user_data) { (void)media_type; (void)sample; (void)channels; (void)bits; (void)user_data; return 0; }
static int mic_stop_cb(enum ZLINK_MEDIA_TYPE media_type, void *user_data) { (void)media_type; (void)user_data; return 0; }

static void register_callbacks(void)
{
	libzlink_session_state_cb_init(session_state_cb);
	libzlink_video_data_cb_init(video_data_cb);
	libzlink_main_audio_start_cb_init(main_audio_start_cb);
	libzlink_main_data_cb_init(main_audio_data_cb);
	libzlink_main_audio_stop_cb_init(main_audio_stop_cb);
	libzlink_video_focus_request_cb_init(video_focus_cb);
	libzlink_audio_focus_request_cb_init(audio_focus_cb);
	libzlink_request_p2p_start_cb_init(request_p2p_cb);
	libzlink_request_wifi_info_cb_init(request_wifi_info_cb);
	libzlink_mic_start_cb_init(mic_start_cb);
	libzlink_mic_stop_cb_init(mic_stop_cb);
}

void zlink_client_run(void)
{
	register_callbacks();
	g_handle = libzlink_init(NULL);
	if (!g_handle) {
		return;
	}
	while (1) {
		if (libzlink_check_ready(g_handle) == 0)
			break;
		sleep(1);
	}
	libzlink_request_state();
	while (1)
		sleep(60);
}

#endif /* ENABLE_CARPLAY */

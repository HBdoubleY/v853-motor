/**
 * CarPlay H.264 decode and VO display module - implementation.
 */
#define _GNU_SOURCE
#ifdef ENABLE_CARPLAY

#include "carplay_display.h"
#include "mpp_compat.h"
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdio.h>

/* Link against libzlink for touch */
extern int libzlink_touch_event(int x, int y, int is_touch_down);

/* ---------- Reserved touch variables (assign from your get-screen-click API) ---------- */
int carplay_touch_screen_x   = 0;
int carplay_touch_screen_y   = 0;
int carplay_touch_screen_down = 0;

/* ---------- Split screen (CarPlay left, DVR right) ---------- */
int carplay_split_screen_enable = 0;
int carplay_split_line_x = 720;

/* ---------- H264 queue ---------- */
#define H264_QUEUE_CAP      16
#define H264_PACKET_MAX     (256 * 1024)

typedef struct {
	char *data;
	int len;
} h264_packet_t;

static struct {
	h264_packet_t slot[H264_QUEUE_CAP];
	int head;
	int tail;
	int count;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	volatile int shutdown;
} g_queue;

/* ---------- Module context ---------- */
static struct {
	int disp_x, disp_y, disp_width, disp_height;
	int session_width, session_height;
	int vo_dev;
	int vo_layer;
	int vo_chn;
	int vdec_chn;
	int clock_chn;
	pthread_t decode_tid;
	volatile int running;
	char *stream_buf;       /* single buffer for VDEC_SendStream */
	size_t stream_buf_size;
	pthread_mutex_t rect_mutex;
} g_ctx;

#define VO_LAYER_DEFAULT  0
#define VO_CHN_DEFAULT     0
#define VDEC_CHN_DEFAULT   0
#define CLOCK_CHN_DEFAULT  0

static void queue_init(void)
{
	pthread_mutex_init(&g_queue.mutex, NULL);
	pthread_cond_init(&g_queue.cond, NULL);
	g_queue.head = g_queue.tail = g_queue.count = 0;
	g_queue.shutdown = 0;
}

static void queue_fini(void)
{
	pthread_mutex_lock(&g_queue.mutex);
	for (int i = 0; i < H264_QUEUE_CAP; i++) {
		if (g_queue.slot[i].data) {
			free(g_queue.slot[i].data);
			g_queue.slot[i].data = NULL;
		}
	}
	g_queue.count = 0;
	g_queue.shutdown = 1;
	pthread_cond_broadcast(&g_queue.cond);
	pthread_mutex_unlock(&g_queue.mutex);
	pthread_mutex_destroy(&g_queue.mutex);
	pthread_cond_destroy(&g_queue.cond);
}

/* Push copy of (data, len). Returns 0 on success, -1 if queue full. */
static int queue_push(const char *data, int len)
{
	if (len <= 0 || len > H264_PACKET_MAX)
		return -1;
	pthread_mutex_lock(&g_queue.mutex);
	if (g_queue.count >= H264_QUEUE_CAP) {
		pthread_mutex_unlock(&g_queue.mutex);
		return -1;
	}
	char *copy = (char *)malloc((size_t)len);
	if (!copy) {
		pthread_mutex_unlock(&g_queue.mutex);
		return -1;
	}
	memcpy(copy, data, (size_t)len);
	g_queue.slot[g_queue.tail].data = copy;
	g_queue.slot[g_queue.tail].len  = len;
	g_queue.tail = (g_queue.tail + 1) % H264_QUEUE_CAP;
	g_queue.count++;
	pthread_cond_signal(&g_queue.cond);
	pthread_mutex_unlock(&g_queue.mutex);
	return 0;
}

/* Pop one packet; caller must free .data. Returns 0 if got one, -1 if shutdown. */
static int queue_pop(h264_packet_t *out)
{
	pthread_mutex_lock(&g_queue.mutex);
	while (g_queue.count == 0 && !g_queue.shutdown)
		pthread_cond_wait(&g_queue.cond, &g_queue.mutex);
	if (g_queue.shutdown && g_queue.count == 0) {
		pthread_mutex_unlock(&g_queue.mutex);
		return -1;
	}
	*out = g_queue.slot[g_queue.head];
	g_queue.slot[g_queue.head].data = NULL;
	g_queue.head = (g_queue.head + 1) % H264_QUEUE_CAP;
	g_queue.count--;
	pthread_mutex_unlock(&g_queue.mutex);
	return 0;
}

/* ---------- Decode thread ---------- */
static void *decode_thread_fn(void *arg)
{
	(void)arg;
	VDEC_STREAM_S stream;
	VIDEO_FRAME_INFO_S frame;
	memset(&stream, 0, sizeof(stream));
	stream.pAddr = (unsigned char *)g_ctx.stream_buf;

	while (g_ctx.running) {
		h264_packet_t pkt;
		if (queue_pop(&pkt) != 0)
			break;
		if (pkt.len > (int)g_ctx.stream_buf_size) {
			free(pkt.data);
			continue;
		}
		memcpy(g_ctx.stream_buf, pkt.data, (size_t)pkt.len);
		free(pkt.data);

		stream.mLen = (unsigned int)pkt.len;
		stream.mbEndOfFrame = TRUE;

		if (AW_MPI_VDEC_SendStream(g_ctx.vdec_chn, &stream, 100) != SUCCESS)
			continue;

		/* Get decoded frame and send to VO */
		if (AW_MPI_VDEC_GetImage(g_ctx.vdec_chn, &frame, 1000) == SUCCESS) {
			AW_MPI_VO_SendFrame(g_ctx.vo_layer, g_ctx.vo_chn, &frame, 0);
			AW_MPI_VDEC_ReleaseImage(g_ctx.vdec_chn, &frame);
		}
	}
	return NULL;
}

/* ---------- Touch: offset/scale and send ---------- */
static void touch_apply_and_send(int screen_x, int screen_y, int is_touch_down)
{
	int disp_x, disp_y, disp_width, disp_height;
	int session_width, session_height;

	pthread_mutex_lock(&g_ctx.rect_mutex);
	disp_x = g_ctx.disp_x;
	disp_y = g_ctx.disp_y;
	disp_width  = g_ctx.disp_width  > 0 ? g_ctx.disp_width  : g_ctx.session_width;
	disp_height = g_ctx.disp_height > 0 ? g_ctx.disp_height : g_ctx.session_height;
	session_width  = g_ctx.session_width;
	session_height = g_ctx.session_height;
	pthread_mutex_unlock(&g_ctx.rect_mutex);

	if (disp_width <= 0 || disp_height <= 0 || session_width <= 0 || session_height <= 0)
		return;
	if (screen_x < disp_x || screen_x >= disp_x + disp_width ||
	    screen_y < disp_y || screen_y >= disp_y + disp_height)
		return;

	int rel_x = screen_x - disp_x;
	int rel_y = screen_y - disp_y;
	int session_x = (int)((long)rel_x * session_width  / disp_width);
	int session_y = (int)((long)rel_y * session_height / disp_height);
	if (session_x < 0) session_x = 0;
	if (session_x > session_width)  session_x = session_width;
	if (session_y < 0) session_y = 0;
	if (session_y > session_height) session_y = session_height;

	libzlink_touch_event(session_x, session_y, is_touch_down);
}

/* ---------- Public API ---------- */
int carplay_display_create(int disp_x, int disp_y, int disp_width, int disp_height,
                           int session_width, int session_height)
{
	ERRORTYPE ret;
	MPP_SYS_CONF_S sys_conf;
	VDEC_CHN_ATTR_S vdec_attr;
	VO_PUB_ATTR_S vo_pub;
	VO_VIDEO_LAYER_ATTR_S layer_attr;
	MPPCallbackInfo cb = { 0 };
	CLOCK_CHN_ATTR_S clock_attr;
	MPP_CHN_S clock_chn, vo_chn;

	if (g_ctx.running)
		return -1;
	if (session_width <= 0 || session_height <= 0)
		return -1;

	memset(&g_ctx, 0, sizeof(g_ctx));
	g_ctx.disp_x = disp_x;
	g_ctx.disp_y = disp_y;
	g_ctx.disp_width  = disp_width  > 0 ? disp_width  : session_width;
	g_ctx.disp_height = disp_height > 0 ? disp_height : session_height;
	g_ctx.session_width  = session_width;
	g_ctx.session_height = session_height;
	g_ctx.vo_dev   = 0;
	g_ctx.vo_layer = VO_LAYER_DEFAULT;
	g_ctx.vo_chn   = VO_CHN_DEFAULT;
	g_ctx.vdec_chn = VDEC_CHN_DEFAULT;
	g_ctx.clock_chn = CLOCK_CHN_DEFAULT;
	g_ctx.stream_buf_size = 4 * 1024 * 1024;
	g_ctx.stream_buf = (char *)malloc(g_ctx.stream_buf_size);
	if (!g_ctx.stream_buf)
		return -1;
	pthread_mutex_init(&g_ctx.rect_mutex, NULL);

	queue_init();

	memset(&sys_conf, 0, sizeof(sys_conf));
	sys_conf.nAlignWidth = 32;
	AW_MPI_SYS_SetConf(&sys_conf);
	ret = AW_MPI_SYS_Init();
	if (ret != SUCCESS) {
		free(g_ctx.stream_buf);
		queue_fini();
		return -1;
	}

	memset(&vdec_attr, 0, sizeof(vdec_attr));
	vdec_attr.mType = PT_H264;
	vdec_attr.mOutputPixelFormat = MM_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
	vdec_attr.mBufSize = (unsigned int)(2 * 1024 * 1024);
	vdec_attr.mPicWidth  = (unsigned int)session_width;
	vdec_attr.mPicHeight  = (unsigned int)session_height;
	vdec_attr.mVdecVideoAttr.mMode = VIDEO_MODE_STREAM;
	ret = AW_MPI_VDEC_CreateChn(g_ctx.vdec_chn, &vdec_attr);
	if (ret != SUCCESS && ret != ERR_VDEC_EXIST) {
		AW_MPI_SYS_Exit();
		free(g_ctx.stream_buf);
		queue_fini();
		return -1;
	}
	AW_MPI_VDEC_RegisterCallback(g_ctx.vdec_chn, &cb);
	AW_MPI_VDEC_StartRecvStream(g_ctx.vdec_chn);

	AW_MPI_VO_Enable(g_ctx.vo_dev);
	AW_MPI_VO_AddOutsideVideoLayer(1);
	AW_MPI_VO_CloseVideoLayer(1);
	AW_MPI_VO_EnableVideoLayer(g_ctx.vo_layer);

	memset(&vo_pub, 0, sizeof(vo_pub));
	AW_MPI_VO_GetPubAttr(g_ctx.vo_dev, &vo_pub);
	AW_MPI_VO_SetPubAttr(g_ctx.vo_dev, &vo_pub);

	memset(&layer_attr, 0, sizeof(layer_attr));
	AW_MPI_VO_GetVideoLayerAttr(g_ctx.vo_layer, &layer_attr);
	layer_attr.stDispRect.X = g_ctx.disp_x;
	layer_attr.stDispRect.Y = g_ctx.disp_y;
	layer_attr.stDispRect.Width  = g_ctx.disp_width;
	layer_attr.stDispRect.Height = g_ctx.disp_height;
	AW_MPI_VO_SetVideoLayerAttr(g_ctx.vo_layer, &layer_attr);

	AW_MPI_VO_CreateChn(g_ctx.vo_layer, g_ctx.vo_chn);
	AW_MPI_VO_RegisterCallback(g_ctx.vo_layer, g_ctx.vo_chn, &cb);
	AW_MPI_VO_SetChnDispBufNum(g_ctx.vo_layer, g_ctx.vo_chn, 2);

	memset(&clock_attr, 0, sizeof(clock_attr));
	clock_attr.nWaitMask = 1 << CLOCK_PORT_INDEX_VIDEO;
	AW_MPI_CLOCK_CreateChn(g_ctx.clock_chn, &clock_attr);
	AW_MPI_CLOCK_RegisterCallback(g_ctx.clock_chn, &cb);
	clock_chn.mModId = MOD_ID_CLOCK;
	clock_chn.mDevId = 0;
	clock_chn.mChnId = g_ctx.clock_chn;
	vo_chn.mModId   = MOD_ID_VOU;
	vo_chn.mDevId   = g_ctx.vo_layer;
	vo_chn.mChnId   = g_ctx.vo_chn;
	AW_MPI_SYS_Bind(&clock_chn, &vo_chn);
	AW_MPI_CLOCK_Start(g_ctx.clock_chn);
	AW_MPI_VO_StartChn(g_ctx.vo_layer, g_ctx.vo_chn);

	g_ctx.running = 1;
	if (pthread_create(&g_ctx.decode_tid, NULL, decode_thread_fn, NULL) != 0) {
		g_ctx.running = 0;
		AW_MPI_VO_StopChn(g_ctx.vo_layer, g_ctx.vo_chn);
		AW_MPI_CLOCK_Stop(g_ctx.clock_chn);
		AW_MPI_CLOCK_DestroyChn(g_ctx.clock_chn);
		AW_MPI_VO_DestroyChn(g_ctx.vo_layer, g_ctx.vo_chn);
		AW_MPI_VO_DisableVideoLayer(g_ctx.vo_layer);
		AW_MPI_VO_RemoveOutsideVideoLayer(1);
		AW_MPI_VO_Disable(g_ctx.vo_dev);
		AW_MPI_VDEC_StopRecvStream(g_ctx.vdec_chn);
		AW_MPI_VDEC_DestroyChn(g_ctx.vdec_chn);
		AW_MPI_SYS_Exit();
		free(g_ctx.stream_buf);
		queue_fini();
		return -1;
	}
	return 0;
}

int carplay_display_feed_h264(const char *data, int len)
{
	if (!data || len <= 0 || !g_ctx.running)
		return -1;
	return queue_push(data, len);
}

void carplay_display_set_rect(int x, int y, int width, int height)
{
	VO_VIDEO_LAYER_ATTR_S layer_attr;
	if (!g_ctx.running)
		return;
	pthread_mutex_lock(&g_ctx.rect_mutex);
	g_ctx.disp_x = x;
	g_ctx.disp_y = y;
	if (width > 0)  g_ctx.disp_width  = width;
	if (height > 0) g_ctx.disp_height = height;
	pthread_mutex_unlock(&g_ctx.rect_mutex);

	memset(&layer_attr, 0, sizeof(layer_attr));
	AW_MPI_VO_GetVideoLayerAttr(g_ctx.vo_layer, &layer_attr);
	layer_attr.stDispRect.X = x;
	layer_attr.stDispRect.Y = y;
	layer_attr.stDispRect.Width  = width  > 0 ? width  : g_ctx.disp_width;
	layer_attr.stDispRect.Height = height > 0 ? height : g_ctx.disp_height;
	AW_MPI_VO_SetVideoLayerAttr(g_ctx.vo_layer, &layer_attr);
}

void carplay_display_destroy(void)
{
	if (!g_ctx.running)
		return;
	g_ctx.running = 0;
	queue_fini();
	pthread_join(g_ctx.decode_tid, NULL);

	AW_MPI_VO_StopChn(g_ctx.vo_layer, g_ctx.vo_chn);
	AW_MPI_CLOCK_Stop(g_ctx.clock_chn);
	AW_MPI_CLOCK_DestroyChn(g_ctx.clock_chn);
	AW_MPI_VO_DestroyChn(g_ctx.vo_layer, g_ctx.vo_chn);
	AW_MPI_VO_DisableVideoLayer(g_ctx.vo_layer);
	AW_MPI_VO_RemoveOutsideVideoLayer(1);
	AW_MPI_VO_Disable(g_ctx.vo_dev);
	AW_MPI_VDEC_StopRecvStream(g_ctx.vdec_chn);
	AW_MPI_VDEC_DestroyChn(g_ctx.vdec_chn);
	AW_MPI_SYS_Exit();

	free(g_ctx.stream_buf);
	g_ctx.stream_buf = NULL;
	g_ctx.session_width = g_ctx.session_height = 0;
	pthread_mutex_destroy(&g_ctx.rect_mutex);
}

void carplay_touch_send(void)
{
	touch_apply_and_send(carplay_touch_screen_x, carplay_touch_screen_y, carplay_touch_screen_down);
}

void carplay_touch_send_xy(int screen_x, int screen_y, int is_touch_down)
{
	touch_apply_and_send(screen_x, screen_y, is_touch_down);
}

#endif /* ENABLE_CARPLAY */

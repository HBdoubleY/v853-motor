/**
 * Zlink client - run in a thread, feed H264 to carplay_display.
 * When ENABLE_CARPLAY is off, this header and implementation are not used.
 */
#ifndef ZLINK_CLIENT_H
#define ZLINK_CLIENT_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef ENABLE_CARPLAY

/** Run zlink client loop (blocking). Call from a dedicated thread. Returns when init fails. */
void zlink_client_run(void);

#endif /* ENABLE_CARPLAY */

#ifdef __cplusplus
}
#endif

#endif /* ZLINK_CLIENT_H */

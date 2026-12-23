#ifndef GLOBAL_H
#define GLOBAL_H

/* Mirror/audio receiver capabilities. */
#define GLOBAL_FEATURES_1 0x5A7FFEE6U
/* Added while the receiver plays videos from a URL: video (bit 0) and HTTP
 * Live Streaming (bit 4). */
#define GLOBAL_FEATURES_VIDEO 0x00000011U
#define GLOBAL_FEATURES_2 0x00000000U
#define GLOBAL_MODEL    "AppleTV14,1"
#define GLOBAL_VERSION  "845.5.1"
#define GLOBAL_DISPLAY_WIDTH        1920
#define GLOBAL_DISPLAY_HEIGHT       1080
#define GLOBAL_DISPLAY_REFRESH_RATE 60
#define GLOBAL_DISPLAY_MAX_FPS      60

#define MAX_HWADDR_LEN 6

#endif

#ifndef HENGEVM_SHARE_H
#define HENGEVM_SHARE_H

#include <stddef.h>

/* What the Mac and the device share: a folder and the clipboard (see share.c). The guest reaches this
   at HV_SHARE_ADDR, port 80, which the network hands to the Unix socket. Returns 0, or -1 if the socket
   can't be made. agent is the gzipped helper that runs inside macOS, served to the guest; it may be NULL. */
#define HV_SHARE_ADDR "10.0.2.4"
#define HV_SHARE_EXTERNAL_PATH "/.henge/external"
#define HV_SHARE_EXTERNAL_IMAGE "WindowsiOS-ExternalDisk.img"
int hv_share_start(const char *folder, const char *socket_path, const char *agent);

/* The app holds the selected folder's security scope until the setter returns.
   Coordination returns -2 if it could not begin the request. */
typedef int (*HvShareOperation)(void *opaque);
typedef int (*HvShareCoordinator)(const char *source, const char *destination, int writing,
                                  HvShareOperation operation, void *opaque);
int hv_share_set_external_folder(const char *folder, HvShareCoordinator coordinator);
/* 1: the same folder is mounted, 0: unavailable, -1: configuration busy. */
int hv_share_external_available(void);

/* The device's clipboard, for the guest to pick up. */
void hv_share_set_clipboard(const char *text);
/* What the guest last copied, once: a malloc'd string, or NULL if nothing is new. */
char *hv_share_take_clipboard(void);
/* Seconds since the helper in macOS was last heard from, or -1 if it never has been. */
long hv_share_agent_seen(void);

/* Enable/disable host SafariSheet handling of guest `/.henge/open-url` requests (0 -> guest falls back to Edge). */
void hv_share_set_url_handler_enabled(int enabled);
int hv_share_url_handler_enabled(void);
/* URL the guest asked the host browser to open (e.g. Google OAuth sign-in), once: malloc'd or NULL. */
char *hv_share_take_open_url(void);
/* Returns 1 (once) when the guest OAuth callback relay completed an auth redirect. */
int hv_share_take_oauth_done(void);

#endif

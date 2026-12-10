/* Compile old-camera binaries with the isolated modern toolchain headers. */
#ifndef NX_REMOTE_COMPAT_H
#define NX_REMOTE_COMPAT_H
#include <features.h>
#undef __GLIBC_USE_C23_STRTOL
#define __GLIBC_USE_C23_STRTOL 0
/* 32 KiB per file-transfer read/send block instead of Mongoose's 4 KiB
 * default. mg_http_transfer_file_data() allocates its scratch buffer on the
 * calling thread's stack; the daemon's main thread has an 8 MiB stack. This
 * is included before mongoose.h by every ARM build (remote backend, gallery
 * panel) so no build script can miss it. */
#ifndef MG_MAX_HTTP_SEND_MBUF
#define MG_MAX_HTTP_SEND_MBUF 32768
#endif
#endif

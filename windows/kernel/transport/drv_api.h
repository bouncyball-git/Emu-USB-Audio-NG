// drv_api.h
//
// What is left of the libusbK API header after the strip: nothing but the
// include funnel for emusbk_shared.h. The giant libusb_request union, the
// ~40 LIBUSB_IOCTL_xxx / LIBUSBK_IOCTL_xxx codes, the compat structs, the
// LIBUSB_DEBUG_* enum (drv_debug.h uses bare integer levels) and
// LIBUSB_MAX_READ_WRITE (nothing referenced it) are all gone.
//
// EMUSBK IOCTL codes and structs live in emusbk_ioctl.h.

#include "emusbk_shared.h"

#ifndef __EMUSBK_DRV_API_H__
#define __EMUSBK_DRV_API_H__

#endif // __EMUSBK_DRV_API_H__

/*
 * Minimal config_ac.h for building the wrapper against an unconfigured
 * xrdp source tree. The wrapper only needs the public-ish module ABI
 * (struct mod / struct xrdp_client_info), not any configure-time features.
 */
#ifndef CONFIG_AC_H
#define CONFIG_AC_H

#define HAVE_STDINT_H 1
#define HAVE_UCHAR_H 1
#define PACKAGE_VERSION "0.10.7"

#endif

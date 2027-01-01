/*
 * version.h - single source of truth for the EasyConnect suite version.
 *
 * Included by every tool's .rc (and available to the C++ sources), so the
 * number shown in Explorer's Properties tab is the same across all binaries
 * and cannot drift from what the tools report.
 */
#ifndef EASYCONNECT_VERSION_H_
#define EASYCONNECT_VERSION_H_

#define EC_VER_MAJOR 0
#define EC_VER_MINOR 9
#define EC_VER_PATCH 1
#define EC_VER_BUILD 0

/* RC needs the comma form for FILEVERSION / PRODUCTVERSION. */
#define EC_VER_RC EC_VER_MAJOR, EC_VER_MINOR, EC_VER_PATCH, EC_VER_BUILD

#define EC_STR2(x) #x
#define EC_STR(x)  EC_STR2(x)

#define EC_VER_STRING  EC_STR(EC_VER_MAJOR) "." EC_STR(EC_VER_MINOR) "." EC_STR(EC_VER_PATCH)
#define EC_VER_STRINGW L"" EC_VER_STRING

#define EC_COMPANY   "EasyConnect"
#define EC_PRODUCT   "EasyConnect Suite"
#define EC_COPYRIGHT "Copyright (C) 2026 the EasyConnect authors."

#endif /* EASYCONNECT_VERSION_H_ */

#pragma once

// Optional installation defaults. Saved Settings values take precedence.
#if !defined(PROSCAN_CLASSIC_CYD) && __has_include("proscan_defaults.local.h")
#include "proscan_defaults.local.h"
#endif

#ifndef PROSCAN_HOME_HOST
#define PROSCAN_HOME_HOST ""
#endif
#ifndef PROSCAN_AWAY_HOST
#define PROSCAN_AWAY_HOST ""
#endif
#ifndef PROSCAN_VPN_GATEWAY
#define PROSCAN_VPN_GATEWAY ""
#endif
#ifndef PROSCAN_HOME_5GHZ_SSID
#define PROSCAN_HOME_5GHZ_SSID ""
#endif
#ifndef PROSCAN_AWAY_24GHZ_SSID
#define PROSCAN_AWAY_24GHZ_SSID ""
#endif

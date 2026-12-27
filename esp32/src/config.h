// Settings fixed at build time (platformio.ini build_flags), with defaults.
#pragma once

#ifndef S4_NAME
#define S4_NAME ""  // empty: the strongest T8L light in range
#endif
#ifndef S4_ADDRESS
#define S4_ADDRESS ""
#endif
#ifndef S4_USER_ID
#define S4_USER_ID "0000000000000000000000000000000000000000"
#endif
#ifndef S4_TZ
#define S4_TZ "UTC0"
#endif
#ifndef S4_HOSTNAME
#define S4_HOSTNAME "s4bridge-esp32"
#endif
#ifndef S4_PORT
#define S4_PORT 8734
#endif
#ifndef S4_OTA_PASSWORD
#define S4_OTA_PASSWORD ""
#endif
#ifndef S4_SETUP_AP
#define S4_SETUP_AP "s4bridge-setup"  // Wi-Fi network the bridge opens until it is given yours
#endif

// Bluetooth transmit power in dBm. The S4 controller's radio is weak, so a
// strong signal from the bridge helps it hear us.
#ifndef S4_TX_POWER
#define S4_TX_POWER 18
#endif

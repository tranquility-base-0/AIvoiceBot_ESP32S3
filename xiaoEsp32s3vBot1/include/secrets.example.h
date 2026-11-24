#ifndef SECRETS_H
#define SECRETS_H

// =============================================================================
// Wi-Fi Credentials (2.4 GHz — supports multiple networks via WiFiMulti)
// =============================================================================
#define WIFI_SSID        "YOUR_WIFI_SSID"
#define WIFI_PASSWORD    "YOUR_WIFI_PASSWORD"

// Optional additional Wi-Fi networks (auto-connects to the strongest in range).
// Uncomment and add as many { "SSID", "PASSWORD" } entries as you like:
// #define WIFI_EXTRA_NETWORKS \
//   { "PhoneHotspot", "YOUR_HOTSPOT_PASSWORD" }, \
//   { "SecondWiFi",   "YOUR_SECOND_PASSWORD" }

// Legacy lowercase aliases for backward compatibility with older sketches
static const char* ssid     = WIFI_SSID;
static const char* password = WIFI_PASSWORD;

// =============================================================================
// Cloud API Keys (Track A: Standalone Cloud Pipeline)
// =============================================================================
#define DEEPGRAM_API_KEY "YOUR_DEEPGRAM_API_KEY"
#define GROQ_API_KEY     "YOUR_GROQ_API_KEY"

#endif // SECRETS_H

#include "identity.h"

#include <esp_mac.h>
#include <string.h>

#include "log.h"

void Identity::begin(LogService& log) {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);

  snprintf(mac_, sizeof(mac_), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

#ifdef VULPDEX_SUFFIX
  snprintf(suffixUpper_, sizeof(suffixUpper_), "%s", VULPDEX_SUFFIX);
#else
  // Two hex digits give 256 identities. The full MAC stays in mac_; only the
  // display/network suffix is short. VULPDEX_SUFFIX is the collision escape
  // hatch when two units would otherwise share an identity.
  snprintf(suffixUpper_, sizeof(suffixUpper_), "%02X", mac[5]);
#endif

  for (size_t i = 0; suffixUpper_[i] != '\0' && i < sizeof(suffixLower_) - 1; ++i) {
    char c = suffixUpper_[i];
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
    suffixLower_[i] = c;
    suffixLower_[i + 1] = '\0';
  }

  snprintf(name_, sizeof(name_), "vulpdex-%s", suffixLower_);
  snprintf(hostname_, sizeof(hostname_), "vulpdex-%s", suffixLower_);
  snprintf(apSsid_, sizeof(apSsid_), "vulpdex-%s", suffixLower_);

  log.info("IDENT", "MAC %s suffix %s name %s", mac_, suffixUpper_, name_);
}

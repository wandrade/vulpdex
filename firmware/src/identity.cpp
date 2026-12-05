#include "identity.h"

#include <esp_mac.h>
#include <string.h>

#include "log.h"

void Identity::begin(LogService& log) {
  uint8_t mac[6] = {0};
  // read the station mac address
  esp_read_mac(mac, ESP_MAC_WIFI_STA);

  // format the mac as uppercase hex
  snprintf(mac_, sizeof(mac_), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

#ifdef VULPDEX_SUFFIX
  // use the build override when one is set
  snprintf(suffixUpper_, sizeof(suffixUpper_), "%s", VULPDEX_SUFFIX);
#else



  // otherwise use the last mac byte
  snprintf(suffixUpper_, sizeof(suffixUpper_), "%02X", mac[5]);
#endif

  // build the lowercase suffix
  for (size_t i = 0; suffixUpper_[i] != '\0' && i < sizeof(suffixLower_) - 1; ++i) {
    char c = suffixUpper_[i];
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
    suffixLower_[i] = c;
    suffixLower_[i + 1] = '\0';
  }

  // derive the product, host and access point names
  snprintf(name_, sizeof(name_), "vulpdex-%s", suffixLower_);
  snprintf(hostname_, sizeof(hostname_), "vulpdex-%s", suffixLower_);
  snprintf(apSsid_, sizeof(apSsid_), "vulpdex-%s", suffixLower_);

  // report the identity once at boot
  log.info("IDENT", "MAC %s suffix %s name %s", mac_, suffixUpper_, name_);
}

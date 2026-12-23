#include "wifi_mesh.h"

#include "esphome/core/application.h"
#include "esphome/core/log.h"

#include "esp_bridge.h"
#include "esp_bridge_config.h"
#include "esp_mesh_lite.h"
#include "esp_mesh_lite_port.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_netif_net_stack.h"
#include "lwip/lwip_napt.h"
#include "lwip/ip4_addr.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <type_traits>
#include <esp_idf_version.h>
#include <freertos/queue.h>
#include <freertos/task.h>

// ESP-IDF 6.1 removed esp_netif_next, which the prebuilt mesh_lite 1.0.2
// library still calls. The old helper was itself unsafe; keep its behavior.
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
extern "C" esp_netif_t *esp_netif_next(esp_netif_t *netif) { return esp_netif_next_unsafe(netif); }
#endif

// IoT Bridge 1.0.1 references this hook, but its patch does not define it with IDF 5.5.
// Reset NAPT through lwIP's public API; a strong implementation from the patch overrides this fallback.
extern "C" __attribute__((weak)) void ip_napt_table_clear(void) {
  auto *softap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (softap_netif == nullptr)
    return;

  auto *lwip_netif = static_cast<struct netif *>(esp_netif_get_netif_impl(softap_netif));
  if (lwip_netif == nullptr)
    return;

  ip_napt_enable_netif(lwip_netif, 0);
  ip_napt_enable_netif(lwip_netif, 1);
}

namespace esphome::wifi_mesh {

static const char *const TAG = "wifi_mesh";
WiFiMesh *global_wifi_mesh_component;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
static constexpr uint32_t SENSOR_MESSAGE_ID = 0x45535048;
static constexpr size_t NODE_ID_LENGTH = 24;
static constexpr size_t SENSOR_KEY_LENGTH = 24;

// Wire format shared by all mesh nodes (little-endian ESP32 targets).
// The reserved bytes keep the layout explicit and the float naturally aligned.
struct SensorPacket {
  uint8_t version;
  char node_id[NODE_ID_LENGTH];
  char key[SENSOR_KEY_LENGTH];
  uint8_t reserved[3];
  float value;
};
static_assert(std::is_trivially_copyable_v<SensorPacket>);
static_assert(sizeof(SensorPacket) == 56);
static_assert(offsetof(SensorPacket, value) == 52);

static WiFiMesh *mesh_instance = nullptr;

static bool read_netif_ipv4(const char *ifkey, esp_netif_ip_info_t *ip_info) {
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey(ifkey);
  if (netif == nullptr || !esp_netif_is_netif_up(netif))
    return false;
  if (esp_netif_get_ip_info(netif, ip_info) != ESP_OK)
    return false;
  return ip_info->ip.addr != 0;
}

WiFiMesh::WiFiMesh() { global_wifi_mesh_component = this; }

static void mesh_wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  (void) arg;
  if (event_base != WIFI_EVENT)
    return;
  switch (event_id) {
    case WIFI_EVENT_AP_STACONNECTED: {
      auto *event = static_cast<wifi_event_ap_staconnected_t *>(event_data);
      ESP_LOGI(TAG, "SoftAP station connected: %02x:%02x:%02x:%02x:%02x:%02x aid=%u", event->mac[0], event->mac[1],
               event->mac[2], event->mac[3], event->mac[4], event->mac[5], event->aid);
      break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
      auto *event = static_cast<wifi_event_ap_stadisconnected_t *>(event_data);
      ESP_LOGW(TAG, "SoftAP station disconnected: %02x:%02x:%02x:%02x:%02x:%02x aid=%u reason=%u", event->mac[0],
               event->mac[1], event->mac[2], event->mac[3], event->mac[4], event->mac[5], event->aid, event->reason);
      break;
    }
    case WIFI_EVENT_AP_START:
      ESP_LOGI(TAG, "SoftAP started");
      break;
    case WIFI_EVENT_AP_STOP:
      ESP_LOGW(TAG, "SoftAP stopped");
      break;
    case WIFI_EVENT_SCAN_DONE: {
      uint8_t primary = 0;
      wifi_second_chan_t secondary = WIFI_SECOND_CHAN_NONE;
      esp_wifi_get_channel(&primary, &secondary);
      auto *event = static_cast<wifi_event_sta_scan_done_t *>(event_data);
      ESP_LOGI(TAG, "Wi-Fi scan done status=%u channel=%u/%u", static_cast<unsigned>(event->status),
               static_cast<unsigned>(primary), static_cast<unsigned>(secondary));
      break;
    }
    case WIFI_EVENT_STA_CONNECTED: {
      auto *event = static_cast<wifi_event_sta_connected_t *>(event_data);
      ESP_LOGI(TAG, "STA connected: ssid='%.*s' bssid=%02x:%02x:%02x:%02x:%02x:%02x channel=%u", event->ssid_len,
               reinterpret_cast<const char *>(event->ssid), event->bssid[0], event->bssid[1], event->bssid[2],
               event->bssid[3], event->bssid[4], event->bssid[5], static_cast<unsigned>(event->channel));
      break;
    }
    case WIFI_EVENT_STA_DISCONNECTED: {
      auto *event = static_cast<wifi_event_sta_disconnected_t *>(event_data);
      ESP_LOGW(TAG, "STA disconnected: reason=%u", static_cast<unsigned>(event->reason));
      break;
    }
    default:
      break;
  }
}

#if CONFIG_MESH_LITE_NODE_INFO_REPORT
static void mesh_node_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  if (arg == nullptr || event_base != ESP_MESH_LITE_EVENT || event_data == nullptr)
    return;
  auto *node = static_cast<const esp_mesh_lite_node_info_t *>(event_data);
  static_cast<WiFiMesh *>(arg)->handle_node_event(event_id, node->mac_addr, node->level, node->ip_addr);
}
#endif

esp_err_t WiFiMesh::process_sensor_packet(uint8_t *data, uint32_t length, uint8_t **out_data, uint32_t *out_length,
                                           uint32_t sequence) {
  (void) sequence;
  *out_data = nullptr;
  *out_length = 0;
  if (mesh_instance == nullptr || data == nullptr || length != sizeof(SensorPacket))
    return ESP_FAIL;
  SensorPacket packet{};
  std::memcpy(&packet, data, sizeof(packet));
  if (packet.version != 1 || packet.node_id[0] == '\0' || packet.node_id[NODE_ID_LENGTH - 1] != '\0' ||
      packet.key[0] == '\0' || packet.key[SENSOR_KEY_LENGTH - 1] != '\0' || !std::isfinite(packet.value))
    return ESP_FAIL;
  auto queue = mesh_instance->received_sensor_queue_;
  if (queue == nullptr || xQueueSend(queue, &packet, 0) != pdTRUE)
    return ESP_FAIL;
  return ESP_OK;
}

void WiFiMesh::handle_node_event(int32_t event_id, const uint8_t *mac, uint8_t level, uint32_t ip_addr) {
#if CONFIG_MESH_LITE_NODE_INFO_REPORT
  if (this->mesh_nodes_mutex_ == nullptr || mac == nullptr)
    return;
  if (event_id != ESP_MESH_LITE_EVENT_NODE_JOIN && event_id != ESP_MESH_LITE_EVENT_NODE_CHANGE &&
      event_id != ESP_MESH_LITE_EVENT_NODE_LEAVE)
    return;
  if (xSemaphoreTake(this->mesh_nodes_mutex_, portMAX_DELAY) != pdTRUE)
    return;
  MeshNodeEntry *match = nullptr;
  MeshNodeEntry *free_slot = nullptr;
  for (auto &entry : this->mesh_nodes_) {
    if (entry.used && std::memcmp(entry.mac, mac, sizeof(entry.mac)) == 0) {
      match = &entry;
      break;
    }
    if (!entry.used && free_slot == nullptr)
      free_slot = &entry;
  }
  if (event_id == ESP_MESH_LITE_EVENT_NODE_LEAVE) {
    if (match != nullptr)
      match->used = false;
  } else {
    MeshNodeEntry *entry = match != nullptr ? match : free_slot;
    if (entry != nullptr) {
      std::memcpy(entry->mac, mac, sizeof(entry->mac));
      entry->level = level;
      entry->ip_addr = ip_addr;
      entry->used = true;
    } else {
      this->mesh_nodes_overflow_ = true;
    }
  }
  xSemaphoreGive(this->mesh_nodes_mutex_);
#else
  (void) event_id;
  (void) mac;
  (void) level;
  (void) ip_addr;
#endif
}

bool WiFiMesh::is_connected() const {
  if (!this->mesh_started_)
    return false;
  const uint8_t level = esp_mesh_lite_get_level();
  if (level == 0)
    return false;
  esp_netif_ip_info_t ip_info{};
  const bool sta_has_ip = read_netif_ipv4("WIFI_STA_DEF", &ip_info);
  if (level > ROOT)
    return sta_has_ip;  // A child reaches the mesh once its station link has an IP.
  if (sta_has_ip)
    return true;  // Root with an upstream router.
  // A root without a router still serves its own mesh through the SoftAP.
  return read_netif_ipv4("WIFI_AP_DEF", &ip_info);
}

network::IPAddresses WiFiMesh::get_ip_addresses() {
  network::IPAddresses addresses{};
  if (!this->is_connected())
    return addresses;
  uint8_t count = 0;
  esp_netif_ip_info_t ip_info{};
  if (read_netif_ipv4("WIFI_STA_DEF", &ip_info))
    addresses[count++] = network::IPAddress(&ip_info.ip);
  if (read_netif_ipv4("WIFI_AP_DEF", &ip_info)) {
    const network::IPAddress ap_address(&ip_info.ip);
    bool duplicate = false;
    for (uint8_t i = 0; i < count; i++) {
      if (addresses[i] == ap_address) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate)
      addresses[count] = ap_address;
  }
  return addresses;
}

void WiFiMesh::setup() {
  if (this->mesh_ssid_.empty() || this->mesh_password_.empty() || this->node_id_.empty()) {
    ESP_LOGE(TAG, "Mesh credentials and node_id must be configured");
    this->mark_failed();
    return;
  }

  // Mesh-Lite relies on IoT Bridge's AP/STA netifs, DHCP server, and Wi-Fi
  // event handlers; plain ESP-IDF default netifs bypass that setup.
  esp_bridge_create_all_netif();

  // The bridge may restore a stale STA profile from NVS and start associating
  // while creating the netif. Stop Wi-Fi so the profiles below are applied
  // before either interface can associate (matches the no_router reference).
  esp_err_t err = esp_wifi_disconnect();
  if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
    ESP_LOGW(TAG, "esp_wifi_disconnect() returned: %s", esp_err_to_name(err));
  }
  err = esp_wifi_stop();
  if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
    ESP_LOGW(TAG, "esp_wifi_stop() returned: %s", esp_err_to_name(err));
  }
  vTaskDelay(pdMS_TO_TICKS(100));

  // Apply the Wi-Fi profiles directly: IoT Bridge's helper overwrites the AP
  // auth mode, prints credentials to the log, and reads past the SSID buffer
  // when the SSID is 32 bytes long.
  wifi_config_t station_config{};
  err = esp_wifi_set_config(WIFI_IF_STA, &station_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize the mesh station interface: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }

  uint8_t ap_mac[6]{};
  err = esp_wifi_get_mac(WIFI_IF_AP, ap_mac);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to read the mesh AP MAC address: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  char mesh_ap_ssid[33]{};
  const int mesh_ap_ssid_length =
      snprintf(mesh_ap_ssid, sizeof(mesh_ap_ssid), "%.25s_%02x%02x%02x", this->mesh_ssid_.c_str(), ap_mac[3],
               ap_mac[4], ap_mac[5]);
  if (mesh_ap_ssid_length <= 0 || mesh_ap_ssid_length >= static_cast<int>(sizeof(mesh_ap_ssid))) {
    ESP_LOGE(TAG, "Mesh SSID is too long for the SoftAP MAC suffix");
    this->mark_failed();
    return;
  }

  wifi_config_t access_point_config{};
  const size_t ap_ssid_length = strlen(mesh_ap_ssid);
  std::memcpy(access_point_config.ap.ssid, mesh_ap_ssid, ap_ssid_length);
  access_point_config.ap.ssid_len = static_cast<uint8_t>(ap_ssid_length);
  strlcpy(reinterpret_cast<char *>(access_point_config.ap.password), this->mesh_password_.c_str(),
          sizeof(access_point_config.ap.password));
  access_point_config.ap.channel = this->channel_;
  access_point_config.ap.max_connection = BRIDGE_SOFTAP_MAX_CONNECT_NUMBER;
  // Force WPA2-PSK only. WPA2/WPA3 transition (SAE) on a SoftAP in APSTA mode
  // can make ESP32-C3 peers fail authentication with AUTH_EXPIRE (reason 2)
  // even though phones connect fine.
  access_point_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
  access_point_config.ap.pmf_cfg.capable = false;
  access_point_config.ap.pmf_cfg.required = false;
  err = esp_wifi_set_config(WIFI_IF_AP, &access_point_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize the mesh access point: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }

  wifi_config_t effective_ap_config{};
  err = esp_wifi_get_config(WIFI_IF_AP, &effective_ap_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to read the mesh access point configuration: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  ESP_LOGI(TAG, "Configured SoftAP ssid='%.*s' channel=%u auth=%u hidden=%u",
           effective_ap_config.ap.ssid_len, reinterpret_cast<const char *>(effective_ap_config.ap.ssid),
           effective_ap_config.ap.channel, static_cast<unsigned>(effective_ap_config.ap.authmode),
           effective_ap_config.ap.ssid_hidden);

  if (this->root_) {
    this->mesh_nodes_mutex_ = xSemaphoreCreateMutex();
    if (this->mesh_nodes_mutex_ == nullptr) {
      ESP_LOGE(TAG, "Failed to allocate mesh node table mutex");
      this->mark_failed();
      return;
    }
  }

  esp_mesh_lite_config_t mesh_config = ESP_MESH_LITE_DEFAULT_INIT();
  // Keep the initial core config aligned with the YAML values instead of
  // relying only on the Kconfig defaults.
  mesh_config.mesh_id = this->mesh_id_;
  mesh_config.max_level = this->maximum_level_;
  mesh_config.softap_ssid = this->mesh_ssid_.c_str();
  mesh_config.softap_password = this->mesh_password_.c_str();
  // Matches Espressif's no_router example: children without router credentials
  // skip the upstream scan, while the root forms the mesh without trying to
  // associate with an empty upstream SSID.
  mesh_config.join_mesh_ignore_router_status = true;
  mesh_config.join_mesh_without_configured_wifi = this->join_without_router_;
  esp_mesh_lite_init(&mesh_config);
  // Drop stale parent/upstream state left in RTC by a previous configuration.
  // A stale parent can make the node reconnect to an old network, moving the
  // SoftAP channel and hiding the mesh until it expires.
  esp_mesh_lite_erase_rtc_store();
  esp_mesh_lite_set_mesh_id(this->mesh_id_, true);

#if CONFIG_MESH_LITE_NODE_INFO_REPORT
  if (this->root_) {
    uint8_t sta_mac[6]{};
    if (esp_wifi_get_mac(WIFI_IF_STA, sta_mac) == ESP_OK &&
        xSemaphoreTake(this->mesh_nodes_mutex_, portMAX_DELAY) == pdTRUE) {
      MeshNodeEntry self{};
      std::memcpy(self.mac, sta_mac, sizeof(self.mac));
      self.level = 1;
      self.used = true;
      this->mesh_nodes_[0] = self;
      xSemaphoreGive(this->mesh_nodes_mutex_);
    }
    err = esp_event_handler_instance_register(ESP_MESH_LITE_EVENT, ESP_EVENT_ANY_ID, &mesh_node_event_handler, this,
                                              &this->mesh_event_instance_);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Failed to register mesh node event handler: %s", esp_err_to_name(err));
    }
  }
#endif

  err = esp_mesh_lite_set_softap_info(mesh_ap_ssid, this->mesh_password_.c_str());
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to set the mesh access point credentials: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }

  if (!this->router_ssid_.empty()) {
    mesh_lite_sta_config_t router_config{};
    const size_t router_ssid_length = std::min(this->router_ssid_.size(), sizeof(router_config.ssid));
    std::memcpy(router_config.ssid, this->router_ssid_.c_str(), router_ssid_length);
    strlcpy(reinterpret_cast<char *>(router_config.password), this->router_password_.c_str(),
            sizeof(router_config.password));
    err = esp_mesh_lite_set_router_config(&router_config);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to configure the upstream WiFi router: %s", esp_err_to_name(err));
      this->mark_failed();
      return;
    }
  }

  if (this->root_)
    err = esp_mesh_lite_set_allowed_level(1);
  else
    err = esp_mesh_lite_set_disallowed_level(1);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to enforce the configured mesh role: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }

  if (this->root_) {
    this->received_sensor_queue_ = xQueueCreate(8, sizeof(SensorPacket));
    if (this->received_sensor_queue_ == nullptr) {
      ESP_LOGE(TAG, "Failed to allocate sensor message queue");
      this->mark_failed();
      return;
    }
    mesh_instance = this;
    // The Mesh-Lite raw handler walks this list until msg_id == 0, so it must be
    // zero-terminated and outlive setup().
    static const esp_mesh_lite_raw_msg_action_t sensor_actions[] = {
        {SENSOR_MESSAGE_ID, 0, WiFiMesh::process_sensor_packet},
        {0, 0, nullptr},
    };
    err = esp_mesh_lite_raw_msg_action_list_register(sensor_actions);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to register sensor message handler: %s", esp_err_to_name(err));
      this->mark_failed();
      return;
    }
  }

  err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &mesh_wifi_event_handler, nullptr, nullptr);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Failed to register Wi-Fi event handler: %s", esp_err_to_name(err));
  }
  err = esp_wifi_start();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start Wi-Fi: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  // ESP32-C3 receivers saturate when two boards sit centimeters apart, and the
  // station then misses the AP authentication response (AUTH_EXPIRE). Cap the
  // transmit power and disable power save so the join is prompt.
  {
    const int tx_power_units = static_cast<int>(lroundf(this->tx_power_ * 4.0f));
    const esp_err_t power_err = esp_wifi_set_max_tx_power(tx_power_units);
    int8_t applied_power = 0;
    const esp_err_t get_power_err = esp_wifi_get_max_tx_power(&applied_power);
    const esp_err_t power_save_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (power_err != ESP_OK || get_power_err != ESP_OK) {
      ESP_LOGW(TAG, "Failed to apply max TX power %d: %s/%s", tx_power_units, esp_err_to_name(power_err),
               esp_err_to_name(get_power_err));
    } else {
      ESP_LOGI(TAG, "Applied max TX power=%d (%.2f dBm), power save %s", static_cast<int>(applied_power),
               static_cast<int>(applied_power) * 0.25f, esp_err_to_name(power_save_err));
    }
    if (power_save_err != ESP_OK)
      ESP_LOGW(TAG, "Failed to disable Wi-Fi power save: %s", esp_err_to_name(power_save_err));
  }
  esp_mesh_lite_start();
  // Mesh-Lite / IoT Bridge may re-apply Wi-Fi config during start; enforce a
  // plain WPA2-PSK SoftAP only if the active config differs.
  {
    wifi_config_t ap_cfg{};
    if (esp_wifi_get_config(WIFI_IF_AP, &ap_cfg) == ESP_OK &&
        (ap_cfg.ap.authmode != WIFI_AUTH_WPA2_PSK || ap_cfg.ap.pmf_cfg.capable || ap_cfg.ap.pmf_cfg.required)) {
      ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
      ap_cfg.ap.pmf_cfg.capable = false;
      ap_cfg.ap.pmf_cfg.required = false;
      const esp_err_t ap_err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
      ESP_LOGI(TAG, "Enforced SoftAP auth=WPA2_PSK: %s", esp_err_to_name(ap_err));
    }
  }
#ifdef WIFI_MESH_LOCAL_SENSOR_COUNT
  for (const auto &local : this->local_sensors_) {
    local.sensor->add_on_state_callback([this, key = local.key](float value) {
      if (this->root_ || !std::isfinite(value))
        return;
      SensorPacket packet{};
      packet.version = 1;
      strlcpy(packet.node_id, this->node_id_.c_str(), sizeof(packet.node_id));
      strlcpy(packet.key, key.c_str(), sizeof(packet.key));
      packet.value = value;
      esp_mesh_lite_msg_config_t message{};
      message.raw_msg.msg_id = SENSOR_MESSAGE_ID;
      // Without a response message ID, Mesh-Lite keeps retransmitting until
      // max_retry is reached, so every reading would be delivered four times.
      message.raw_msg.max_retry = 0;
      message.raw_msg.retry_interval = 500;
      message.raw_msg.data = reinterpret_cast<const uint8_t *>(&packet);
      message.raw_msg.size = sizeof(packet);
      message.raw_msg.raw_resend = esp_mesh_lite_send_raw_msg_to_root;
      esp_err_t send_err = esp_mesh_lite_send_msg(ESP_MESH_LITE_RAW_MSG, &message);
      if (send_err != ESP_OK)
        ESP_LOGW(TAG, "Could not send sensor '%s' to mesh root: %s", key.c_str(), esp_err_to_name(send_err));
    });
  }
#endif
  this->mesh_started_ = true;
  ESP_LOGI(TAG, "ESP-Mesh-Lite started as %s on channel %u (mesh ID %u)",
           this->root_ ? LOG_STR_LITERAL("root") : LOG_STR_LITERAL("child"), this->channel_, this->mesh_id_);
}

void WiFiMesh::dump_config() {
  ESP_LOGCONFIG(TAG, "WiFi Mesh:");
  ESP_LOGCONFIG(TAG, "  Role: %s", this->root_ ? LOG_STR_LITERAL("root") : LOG_STR_LITERAL("child"));
  ESP_LOGCONFIG(TAG, "  Node ID: %s", this->node_id_.c_str());
  ESP_LOGCONFIG(TAG, "  Mesh ID: %u", static_cast<unsigned>(this->mesh_id_));
  ESP_LOGCONFIG(TAG, "  Channel: %u", static_cast<unsigned>(this->channel_));
  ESP_LOGCONFIG(TAG, "  Maximum level: %u", static_cast<unsigned>(this->maximum_level_));
  ESP_LOGCONFIG(TAG, "  TX power: %.2f dBm", this->tx_power_);
  ESP_LOGCONFIG(TAG, "  Join without router: %s",
                this->join_without_router_ ? LOG_STR_LITERAL("yes") : LOG_STR_LITERAL("no"));
  ESP_LOGCONFIG(TAG, "  Upstream router configured: %s",
                !this->router_ssid_.empty() ? LOG_STR_LITERAL("yes") : LOG_STR_LITERAL("no"));
#ifdef WIFI_MESH_LOCAL_SENSOR_COUNT
  ESP_LOGCONFIG(TAG, "  Local sensors: %u", static_cast<unsigned>(this->local_sensors_.size()));
#else
  ESP_LOGCONFIG(TAG, "  Local sensors: 0");
#endif
#ifdef WIFI_MESH_REMOTE_SENSOR_COUNT
  ESP_LOGCONFIG(TAG, "  Remote sensors: %u", static_cast<unsigned>(this->remote_sensors_.size()));
#else
  ESP_LOGCONFIG(TAG, "  Remote sensors: 0");
#endif
}

void WiFiMesh::loop() {
  const uint32_t now = App.get_loop_component_start_time();

  if (now - this->last_mesh_status_log_ms_ >= 10000) {
    this->last_mesh_status_log_ms_ = now;
    wifi_mode_t mode = WIFI_MODE_NULL;
    uint8_t primary_channel = 0;
    wifi_second_chan_t secondary_channel = WIFI_SECOND_CHAN_NONE;
    const esp_err_t mode_err = esp_wifi_get_mode(&mode);
    const esp_err_t channel_err = esp_wifi_get_channel(&primary_channel, &secondary_channel);
    const uint8_t level = esp_mesh_lite_get_level();
    if (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA) {
      wifi_config_t ap_config{};
      wifi_sta_list_t stations{};
      const esp_err_t ap_err = esp_wifi_get_config(WIFI_IF_AP, &ap_config);
      const esp_err_t stations_err = esp_wifi_ap_get_sta_list(&stations);
      ESP_LOGI(TAG,
               "Mesh status: role=%s level=%u mode=%u AP='%.*s' config_channel=%u radio_channel=%u/%u clients=%u "
               "(%s/%s/%s/%s)",
               this->root_ ? LOG_STR_LITERAL("root") : LOG_STR_LITERAL("child"), level, static_cast<unsigned>(mode),
               ap_config.ap.ssid_len, reinterpret_cast<const char *>(ap_config.ap.ssid), ap_config.ap.channel,
               static_cast<unsigned>(primary_channel), static_cast<unsigned>(secondary_channel),
               static_cast<unsigned>(stations.num), esp_err_to_name(mode_err), esp_err_to_name(ap_err),
               esp_err_to_name(channel_err), esp_err_to_name(stations_err));
    } else {
      // Leaf nodes at the maximum level run in STA-only mode with SoftAP disabled.
      ESP_LOGI(TAG, "Mesh status: role=%s level=%u mode=%u radio_channel=%u/%u SoftAP=disabled (%s/%s)",
               this->root_ ? LOG_STR_LITERAL("root") : LOG_STR_LITERAL("child"), level, static_cast<unsigned>(mode),
               static_cast<unsigned>(primary_channel), static_cast<unsigned>(secondary_channel),
               esp_err_to_name(mode_err), esp_err_to_name(channel_err));
    }
#if CONFIG_MESH_LITE_NODE_INFO_REPORT
    if (this->root_) {
      std::array<MeshNodeEntry, MAX_TRACKED_NODES> snapshot{};
      bool overflow = false;
      if (this->mesh_nodes_mutex_ != nullptr && xSemaphoreTake(this->mesh_nodes_mutex_, portMAX_DELAY) == pdTRUE) {
        snapshot = this->mesh_nodes_;
        overflow = this->mesh_nodes_overflow_;
        this->mesh_nodes_overflow_ = false;
        xSemaphoreGive(this->mesh_nodes_mutex_);
      }
      uint32_t node_count = 0;
      for (const auto &node : snapshot) {
        if (node.used)
          node_count++;
      }
      ESP_LOGI(TAG, "Mesh-Lite tracked nodes: %u", static_cast<unsigned>(node_count));
      if (overflow)
        ESP_LOGW(TAG, "Mesh node table is full; some nodes are not shown");
      size_t written = 0;
      uint32_t child_count = 0;
      bool truncated = false;
      for (const auto &node : snapshot) {
        if (!node.used)
          continue;
        ESP_LOGI(TAG, "  node level=%u mac=%02x:%02x:%02x:%02x:%02x:%02x", node.level, node.mac[0], node.mac[1],
                 node.mac[2], node.mac[3], node.mac[4], node.mac[5]);
        if (node.level <= 1)
          continue;
        if (child_count == 0) {
          const int result = snprintf(this->address_table_, sizeof(this->address_table_), "level\tMAC\tIPv4");
          written = result > 0 ? static_cast<size_t>(result) : 0;
        }
        ip4_addr_t child_ip{};
        child_ip.addr = node.ip_addr;
        char ip_text[16]{};
        ip4addr_ntoa_r(&child_ip, ip_text, sizeof(ip_text));
        char row[80];
        const int row_length = snprintf(row, sizeof(row), "\n%u\t%02x:%02x:%02x:%02x:%02x:%02x\t%s", node.level,
                                        node.mac[0], node.mac[1], node.mac[2], node.mac[3], node.mac[4], node.mac[5],
                                        ip_text);
        if (row_length > 0 && written + static_cast<size_t>(row_length) < sizeof(this->address_table_)) {
          std::memcpy(this->address_table_ + written, row, static_cast<size_t>(row_length) + 1);
          written += static_cast<size_t>(row_length);
        } else {
          truncated = true;
        }
        child_count++;
      }
      if (child_count == 0)
        snprintf(this->address_table_, sizeof(this->address_table_), "No child nodes connected");
      if (truncated)
        ESP_LOGW(TAG, "Address table truncated");
      if (this->address_table_sensor_ != nullptr && strcmp(this->last_address_table_, this->address_table_) != 0) {
        strlcpy(this->last_address_table_, this->address_table_, sizeof(this->last_address_table_));
        this->address_table_sensor_->publish_state(this->address_table_);
        ESP_LOGI(TAG, "Mesh child address table:\n%s", this->address_table_);
      }
    }
#endif
  }
  if (!this->root_ || this->received_sensor_queue_ == nullptr)
    return;
  SensorPacket packet{};
  while (xQueueReceive(this->received_sensor_queue_, &packet, 0) == pdTRUE) {
#ifdef WIFI_MESH_REMOTE_SENSOR_COUNT
    for (const auto &remote : this->remote_sensors_) {
      if (remote.node_id == packet.node_id && remote.key == packet.key) {
        ESP_LOGD(TAG, "Received sensor '%s' from node '%s': %.3f", packet.key, packet.node_id, packet.value);
        remote.sensor->publish_state(packet.value);
        break;
      }
    }
#endif
  }
}

}  // namespace esphome::wifi_mesh

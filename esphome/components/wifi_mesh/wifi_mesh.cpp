#include "wifi_mesh.h"

#include "esphome/core/application.h"
#include "esphome/core/log.h"

#include "esp_bridge.h"
#include "esp_mesh_lite.h"
#include "esp_mesh_lite_port.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_netif_net_stack.h"
#include "lwip/lwip_napt.h"
#include "lwip/ip4_addr.h"

#include <cstring>
#include <cmath>
#include <cstdio>
#include <freertos/queue.h>
#include <freertos/task.h>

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
static constexpr uint32_t SENSOR_MESSAGE_ID = 0x45535048;
static constexpr size_t NODE_ID_LENGTH = 24;
static constexpr size_t SENSOR_KEY_LENGTH = 24;

struct SensorPacket {
  uint8_t version;
  char node_id[NODE_ID_LENGTH];
  char key[SENSOR_KEY_LENGTH];
  float value;
};

static WiFiMesh *mesh_instance = nullptr;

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

esp_err_t WiFiMesh::process_sensor_packet(uint8_t *data, uint32_t length, uint8_t **out_data, uint32_t *out_length,
                                           uint32_t sequence) {
  (void) sequence;
  *out_data = nullptr;
  *out_length = 0;
  if (mesh_instance == nullptr || data == nullptr || length != sizeof(SensorPacket))
    return ESP_FAIL;
  SensorPacket packet{};
  std::memcpy(&packet, data, sizeof(packet));
  if (packet.version != 1 || packet.node_id[NODE_ID_LENGTH - 1] != '\0' ||
      packet.key[SENSOR_KEY_LENGTH - 1] != '\0' || !std::isfinite(packet.value))
    return ESP_FAIL;
  auto queue = mesh_instance->received_sensor_queue_;
  if (queue == nullptr || xQueueSend(queue, &packet, 0) != pdTRUE)
    return ESP_FAIL;
  return ESP_OK;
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

  wifi_config_t station_config{};
  err = esp_bridge_wifi_set_config(WIFI_IF_STA, &station_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize the mesh station interface: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }

  wifi_config_t access_point_config{};
  std::memcpy(access_point_config.ap.ssid, this->mesh_ssid_.c_str(), this->mesh_ssid_.size());
  // Keep ssid_len at zero: IoT Bridge appends the AP MAC suffix in
  // esp_bridge_wifi_set_config(), and ESP-IDF then derives the final length.
  strlcpy(reinterpret_cast<char *>(access_point_config.ap.password), this->mesh_password_.c_str(),
          sizeof(access_point_config.ap.password));
  if (this->channel_ > 0) {
    access_point_config.ap.channel = this->channel_;
  }
  // Force WPA2-PSK only. WPA2/WPA3 transition (SAE) on a SoftAP in APSTA mode
  // can make ESP32-C3 peers fail authentication with AUTH_EXPIRE (reason 2)
  // even though phones connect fine.
  access_point_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
  access_point_config.ap.pmf_cfg.capable = false;
  access_point_config.ap.pmf_cfg.required = false;
  err = esp_bridge_wifi_set_config(WIFI_IF_AP, &access_point_config);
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
  ESP_LOGI(TAG, "Configured SoftAP ssid='%.*s' channel=%u auth=%u hidden=%u", effective_ap_config.ap.ssid_len,
           reinterpret_cast<const char *>(effective_ap_config.ap.ssid), effective_ap_config.ap.channel,
           static_cast<unsigned>(effective_ap_config.ap.authmode), effective_ap_config.ap.ssid_hidden);

  uint8_t ap_mac[6]{};
  err = esp_wifi_get_mac(WIFI_IF_AP, ap_mac);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to read the mesh AP MAC address: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  char mesh_ap_ssid[33]{};
  snprintf(mesh_ap_ssid, sizeof(mesh_ap_ssid), "%.25s_%02x%02x%02x", this->mesh_ssid_.c_str(), ap_mac[3], ap_mac[4],
           ap_mac[5]);

  esp_mesh_lite_config_t mesh_config = ESP_MESH_LITE_DEFAULT_INIT();
  // Match Espressif's no_router example: set join flags here, then set mesh_id
  // and SoftAP info explicitly. The SoftAP SSID/password are provided via
  // esp_mesh_lite_set_softap_info() below (base SSID for scanning, MAC-suffixed
  // SSID for the actual SoftAP).
  mesh_config.join_mesh_ignore_router_status = true;
  mesh_config.max_level = this->maximum_level_;
  // Matches the no_router reference: without an upstream router both roles set
  // this, which stops Mesh-Lite from scanning for upstream networks. A root
  // that keeps scanning moves the radio off its SoftAP channel and child
  // authentication then expires (AUTH_EXPIRE).
  mesh_config.join_mesh_without_configured_wifi = this->join_without_router_;
  esp_mesh_lite_init(&mesh_config);
  // Drop stale parent/upstream state left in RTC by a previous configuration.
  // A stale parent can make the node reconnect to an old network, moving the
  // SoftAP channel and hiding the mesh until it expires.
  esp_mesh_lite_erase_rtc_store();
  esp_mesh_lite_set_mesh_id(this->mesh_id_, true);

  err = esp_mesh_lite_set_softap_info(mesh_ap_ssid, this->mesh_password_.c_str());
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to set the mesh access point credentials: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }

  if (!this->router_ssid_.empty()) {
    mesh_lite_sta_config_t router_config{};
    std::memcpy(router_config.ssid, this->router_ssid_.c_str(), this->router_ssid_.size());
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
    esp_wifi_get_max_tx_power(&applied_power);
    const esp_err_t power_save_err = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "Applied max TX power=%d (0.25 dBm units) %s, power save %s",
             static_cast<int>(applied_power), esp_err_to_name(power_err), esp_err_to_name(power_save_err));
  }
  esp_mesh_lite_start();
  // Mesh-Lite / IoT Bridge may re-apply Wi-Fi config during start; re-enforce
  // a plain WPA2-PSK SoftAP so ESP32-C3 peers can authenticate in APSTA mode.
  {
    wifi_config_t ap_cfg{};
    if (esp_wifi_get_config(WIFI_IF_AP, &ap_cfg) == ESP_OK) {
      ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
      ap_cfg.ap.pmf_cfg.capable = false;
      ap_cfg.ap.pmf_cfg.required = false;
      esp_err_t ap_err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
      ESP_LOGI(TAG, "Re-applied SoftAP auth=WPA2_PSK: %s", esp_err_to_name(ap_err));
    }
  }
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
  ESP_LOGI(TAG, "ESP-Mesh-Lite started as %s on channel %u (mesh ID %u)", this->root_ ? "root" : "child",
           this->channel_, this->mesh_id_);
}

void WiFiMesh::loop() {
  const uint32_t now = App.get_loop_component_start_time();

  if (now - this->last_mesh_status_log_ms_ >= 10000) {
    this->last_mesh_status_log_ms_ = now;
    wifi_mode_t mode{};
    uint8_t primary_channel = 0;
    wifi_second_chan_t secondary_channel = WIFI_SECOND_CHAN_NONE;
    wifi_config_t ap_config{};
    wifi_sta_list_t stations{};
    const esp_err_t mode_err = esp_wifi_get_mode(&mode);
    const esp_err_t channel_err = esp_wifi_get_channel(&primary_channel, &secondary_channel);
    const esp_err_t ap_err = esp_wifi_get_config(WIFI_IF_AP, &ap_config);
    const esp_err_t stations_err = esp_wifi_ap_get_sta_list(&stations);
    ESP_LOGI(TAG, "Mesh status: role=%s level=%u mode=%u AP='%.*s' config_channel=%u radio_channel=%u/%u clients=%u (%s/%s/%s/%s)",
             this->root_ ? "root" : "child", esp_mesh_lite_get_level(), static_cast<unsigned>(mode),
             ap_config.ap.ssid_len, reinterpret_cast<const char *>(ap_config.ap.ssid), ap_config.ap.channel,
             static_cast<unsigned>(primary_channel), static_cast<unsigned>(secondary_channel),
             static_cast<unsigned>(stations.num), esp_err_to_name(mode_err), esp_err_to_name(ap_err),
             esp_err_to_name(channel_err), esp_err_to_name(stations_err));
#if CONFIG_MESH_LITE_NODE_INFO_REPORT
    uint32_t node_count = 0;
    const node_info_list_t *node = esp_mesh_lite_get_nodes_list(&node_count);
    ESP_LOGI(TAG, "Mesh-Lite descendants: %u", static_cast<unsigned>(node_count));
    std::string address_table = "No child nodes connected";
    uint32_t child_count = 0;
    for (uint32_t i = 0; node != nullptr && i < node_count; i++, node = node->next) {
      if (node->node == nullptr)
        continue;
      ESP_LOGI(TAG, "  node level=%u mac=%02x:%02x:%02x:%02x:%02x:%02x", node->node->level,
               node->node->mac_addr[0], node->node->mac_addr[1], node->node->mac_addr[2], node->node->mac_addr[3],
               node->node->mac_addr[4], node->node->mac_addr[5]);
      if (!this->root_ || node->node->level <= 1)
        continue;
      ip4_addr_t child_ip{};
      child_ip.addr = node->node->ip_addr;
      char ip_text[16]{};
      ip4addr_ntoa_r(&child_ip, ip_text, sizeof(ip_text));
      if (child_count == 0)
        address_table = "level\tMAC\tIPv4";
      char row[96];
      snprintf(row, sizeof(row), "\n%u\t%02x:%02x:%02x:%02x:%02x:%02x\t%s", node->node->level,
               node->node->mac_addr[0], node->node->mac_addr[1], node->node->mac_addr[2], node->node->mac_addr[3],
               node->node->mac_addr[4], node->node->mac_addr[5], ip_text);
      address_table += row;
      child_count++;
    }
    if (this->root_ && this->address_table_sensor_ != nullptr && address_table != this->last_address_table_) {
      this->last_address_table_ = address_table;
      this->address_table_sensor_->publish_state(address_table);
      ESP_LOGI(TAG, "Mesh child address table:\n%s", address_table.c_str());
    }
#endif
  }
  if (!this->root_ || this->received_sensor_queue_ == nullptr)
    return;
  SensorPacket packet{};
  while (xQueueReceive(this->received_sensor_queue_, &packet, 0) == pdTRUE) {
    for (const auto &remote : this->remote_sensors_) {
      if (remote.node_id == packet.node_id && remote.key == packet.key) {
        ESP_LOGD(TAG, "Received sensor '%s' from node '%s': %.3f", packet.key, packet.node_id, packet.value);
        remote.sensor->publish_state(packet.value);
        break;
      }
    }
  }
}

}  // namespace esphome::wifi_mesh

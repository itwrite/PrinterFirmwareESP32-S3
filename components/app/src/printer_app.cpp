// printer_app.cpp —— 组装与启动
#include "app/printer_app.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_mac.h"
#include "platform_esp/display_service.h"
#include "platform_esp/log_adapter.h"
#include "platform_esp/mdns_broadcast.h"
#include "platform_esp/task_layout.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

namespace ijpd {
namespace {
constexpr const char* kTag = "app";
constexpr uint32_t kAirPrintRetryDelayMs = 3000;
}

PrinterApp& PrinterApp::instance() noexcept {
    static PrinterApp app;
    return app;
}

void PrinterApp::set_config(const PrinterConfig* config) noexcept {
    if (config != nullptr) config_ = *config;
}

void PrinterApp::set_hal_bundle(const PrinterHalBundle& bundle) noexcept {
    hal_bundle_ = bundle;
}

// ---------------------------------------------------------------- Router 钩子

Err PrinterApp::hook_device_info(void* user, JsonWriter& w) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    self->mem_.refresh();  // 实时 PSRAM 余量
    self->di_.psram_available = self->mem_.psram_available;
    self->di_.psram_sizes_valid = self->mem_.psram_available;
    self->di_.psram_total_bytes = self->mem_.psram_total_bytes;
    self->di_.psram_free_bytes = self->mem_.psram_free_bytes;
    return write_device_info_result(w, self->di_);
}

Err PrinterApp::hook_start_provisioning(void* user, JsonWriter& w) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    if (PrintService::instance().has_active_job()) return Err::JOB_ALREADY_RUNNING;
#if defined(IJPD_AIRPRINT_ENABLED)
    if (self->airprint_probe_.started() && self->airprint_probe_.has_active_job()) {
        return Err::JOB_ALREADY_RUNNING;
    }
#endif
    if (self->wifi_.request_provisioning() != Err::OK) return Err::INTERNAL_ERROR;
    if (!w.begin_object() ||
        !w.kv_cstr("status", "portal_starting") ||
        !w.kv_cstr("ssid", "IJPD-Setup-XXXX") ||
        !w.kv_cstr("ip", "192.168.4.1") ||
        !w.kv_i64("port", 80) ||
        !w.end_object()) {
        return Err::INTERNAL_ERROR;
    }
    return Err::OK;
}

Err PrinterApp::hook_print_status(void*, JsonWriter& w) noexcept {
    return PrintService::hook_print_status(&PrintService::instance(), w);
}

Err PrinterApp::hook_start_print(void*, const StartPrintParams& p, JsonWriter& w) noexcept {
    return PrintService::hook_start_print(&PrintService::instance(), p, w);
}

Err PrinterApp::hook_pause_print(void* user, JsonWriter& w) noexcept {
    return PrintService::hook_pause_print(&PrintService::instance(), w);
}

Err PrinterApp::hook_resume_print(void* user, JsonWriter& w) noexcept {
    return PrintService::hook_resume_print(&PrintService::instance(), w);
}

Err PrinterApp::hook_cancel_print(void*, const CancelPrintParams& p, JsonWriter& w) noexcept {
    return PrintService::hook_cancel_print(&PrintService::instance(), p, w);
}

Err PrinterApp::hook_feed_paper(void*, const FeedPaperParams& p, JsonWriter& w) noexcept {
    return PrintService::hook_feed_paper(&PrintService::instance(), p, w);
}

Err PrinterApp::hook_stepper_hw_test(void* user, const StepperTestParams& p,
                                     JsonWriter& w) noexcept {
#if defined(IJPD_STEPPER_GPIO_TEST_ENABLED)
    auto* self = static_cast<PrinterApp*>(user);
    if (self == nullptr || PrintService::instance().has_active_job()) {
        return Err::JOB_ALREADY_RUNNING;
    }
    const Err result =
        p.frequency_hz > 1000u
            // 打印速度区间:走带斜坡的打印运动路径(定频直接起振会失步)
            ? self->tmc2209_stepper_.move_for_print(
                p.axis, p.pulses, p.frequency_hz, p.direction_high, nullptr)
            : self->tmc2209_stepper_.diagnostic_pulses(
                p.axis, p.pulses, p.frequency_hz, p.direction_high);
    if (result != Err::OK) return result;
    const uint64_t distance_um =
        (static_cast<uint64_t>(p.pulses) * 1000u +
         Tmc2209StepperHal::kStepsPerMm / 2u) /
        Tmc2209StepperHal::kStepsPerMm;
    return w.begin_object() &&
                   w.kv_cstr("axis", p.axis == StepperAxis::XCarriage ? "x" : "y") &&
                   w.kv_i64("pulses", p.pulses) &&
                   w.kv_i64("frequency_hz",
                            static_cast<int64_t>(p.frequency_hz)) &&
                   w.kv_bool("direction_high", p.direction_high) &&
                   w.kv_i64("distance_um", static_cast<int64_t>(distance_um)) &&
                   w.end_object()
               ? Err::OK
               : Err::INTERNAL_ERROR;
#else
    (void)user;
    (void)p;
    (void)w;
    return Err::UNSUPPORTED;
#endif
}

Err PrinterApp::hook_configure_wifi(void* user, const ConfigureWifiParams& p,
                                    JsonWriter& w) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    if (self == nullptr) return Err::INVALID_ARGUMENT;
    if (PrintService::instance().has_active_job()) {
        return Err::JOB_ALREADY_RUNNING;
    }
    const Err saved = self->wifi_.configure_credentials(p.ssid, p.password);
    if (saved != Err::OK) return saved;
    if (!w.begin_object() || !w.kv_cstr("status", "saved_restarting") ||
        !w.kv_cstr("ssid", p.ssid) || !w.end_object()) {
        return Err::INTERNAL_ERROR;
    }
    // The 100 ms service tick restarts only after this hook returns and the
    // control response has been sent to the client.
    self->wifi_restart_deadline_ms_ =
        static_cast<uint32_t>(task_layout::now_ms()) + 2000u;
    self->wifi_restart_pending_ = true;
    return Err::OK;
}

Err PrinterApp::hook_cut_paper(void*, JsonWriter& w) noexcept {
    return PrintService::hook_cut_paper(&PrintService::instance(), w);
}

// ---------------------------------------------------------------- Host 适配

void PrinterApp::tcp_feed(void* user, int ch, const uint8_t* data, size_t len) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    self->plane_.feed(ch, data, len, task_layout::now_ms());
}

void PrinterApp::tcp_tick(void* user) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    self->tick_services_();
}

void PrinterApp::service_tick_task_(void* user) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    while (self->service_tick_running_) {
        self->tick_services_();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    vTaskDeleteWithCaps(nullptr);
}

#if defined(IJPD_AIRPRINT_ENABLED)
void PrinterApp::airprint_start_task_(void* user) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    const Err result = self->airprint_probe_.start(
        nullptr, nullptr, self->airprint_capabilities_,
        self->hal_bundle_.printhead, self->config_.airprint.accept_print_jobs);
    if (result == Err::OK) {
        self->airprint_started_ = true;
        self->airprint_retry_after_ms_ = 0;
        IJPD_LOGI(kTag, "AirPrint HTTP service started on TCP %u (print_jobs=%s)",
                  static_cast<unsigned>(self->airprint_capabilities_.ipp_port),
                  self->config_.airprint.accept_print_jobs ? "enabled" : "query-only");
    } else {
        IJPD_LOGE(kTag, "AirPrint service start failed: %s", err_name(result));
        self->airprint_retry_after_ms_ = task_layout::now_ms() + kAirPrintRetryDelayMs;
    }
    self->airprint_start_queued_ = false;
    vTaskDelete(nullptr);
}
#endif

void PrinterApp::tick_services_() noexcept {
    const uint32_t now_ms = static_cast<uint32_t>(task_layout::now_ms());
    if (wifi_restart_pending_ &&
        static_cast<int32_t>(now_ms - wifi_restart_deadline_ms_) >= 0) {
        wifi_restart_pending_ = false;
        esp_restart();
    }
    if (config_.services.ble) ble_.poll();  // BLE 队列 -> 控制面
    if (config_.services.mqtt) mqtt_.poll();
    plane_.tick(task_layout::now_ms());
    wifi_.process_pending_requests();
    PrintService::instance().tick();  // 任务超时看护
    wifi_.stop_portal_if_connected();  // Wi-Fi 连上后关配网门户
    // mDNS 惰性启动:网络栈(netif)就绪后 mdns_init 才能成功,
    // 每 tick 重试直至成功(成功一次后不再进此分支)。
    // SoftAP 热点直连(portal_active)同样要广播:ESP-IDF mDNS 默认绑定
    // 所有 netif,AP netif 有 IP(DHCP server)即可应答 App 的查询。
    if (!mdns_started_ && config_.services.ijpd_tcp &&
        (wifi_.connected() || wifi_.portal_active())) {
        // device_id_ 形如 "IJPD-71D5D0":取 MAC 三字节十六进制转小写做主机名
        char lower[9] = {0};
        for (int i = 0; i < 6 && device_id_[5 + i]; ++i) {
            lower[i] = static_cast<char>(tolower(device_id_[5 + i]));
        }
        char hostname[24];
        snprintf(hostname, sizeof(hostname), "ijpd-%s", lower);
        if (mdns_broadcast_start(hostname, device_id_, config_.fw_version) ==
            Err::OK) {
            mdns_started_ = true;
        }
    }
#if defined(IJPD_AIRPRINT_ENABLED)
    queue_airprint_start_();
    start_airprint_mdns_if_ready_();
#endif
}

#if defined(IJPD_AIRPRINT_ENABLED)
void PrinterApp::queue_airprint_start_() noexcept {
    if (airprint_started_ || airprint_start_queued_ || !config_.services.airprint ||
        task_layout::now_ms() < airprint_retry_after_ms_) {
        return;
    }

    airprint_start_queued_ = true;
    const Err spawn_error = task_layout::spawn_with_caps(
        "air_start", airprint_start_task_, this, 0,
        task_layout::kPrioCtrl, task_layout::kStackAirPrint,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (spawn_error != Err::OK) {
        airprint_start_queued_ = false;
        airprint_retry_after_ms_ = task_layout::now_ms() + kAirPrintRetryDelayMs;
        IJPD_LOGE(kTag, "AirPrint start task spawn failed: %s", err_name(spawn_error));
    }
}

void PrinterApp::start_airprint_mdns_if_ready_() noexcept {
    if (!airprint_started_ || airprint_mdns_started_ ||
        (!wifi_.connected() && !wifi_.portal_active()) ||
        task_layout::now_ms() < airprint_mdns_retry_after_ms_) {
        return;
    }
    char lower[9] = {};
    for (int i = 0; i < 6 && device_id_[5 + i]; ++i) {
        lower[i] = static_cast<char>(tolower(device_id_[5 + i]));
    }
    char hostname[24] = {};
    snprintf(hostname, sizeof(hostname), "ijpd-%s", lower);
    const Err result = airprint_probe_.start_mdns(hostname, device_id_);
    if (result == Err::OK) {
        airprint_mdns_started_ = true;
        airprint_mdns_retry_after_ms_ = 0;
        IJPD_LOGI(kTag, "AirPrint DNS-SD published as _ipp._tcp");
    } else {
        airprint_mdns_retry_after_ms_ = task_layout::now_ms() + kAirPrintRetryDelayMs;
        IJPD_LOGW(kTag, "AirPrint DNS-SD start failed: %s", err_name(result));
    }
}
#endif

void PrinterApp::tcp_channel_closed(void* user, int ch) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    self->plane_.detach(ch);
}

void PrinterApp::tcp_register_sink(void* user, int ch, void* sink_user,
                                   ControlTcpServer::SendFn send) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    ControlPlane::Sink sink{sink_user,
                            reinterpret_cast<ControlPlane::SendFn>(send)};
    self->plane_.set_sink(ch, sink);
}

void PrinterApp::ble_feed(void* user, const uint8_t* data, size_t len) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    IJPD_LOGI(kTag, "ble control feed len=%u", static_cast<unsigned>(len));
    self->plane_.feed(ControlPlane::kChannelBle, data, len, task_layout::now_ms());
}

Err PrinterApp::ble_send(void* user, const uint8_t* data, size_t len) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    const Err result = self->ble_.send(data, len);
    static uint32_t s_fail_count = 0;
    if (result != Err::OK) {
        // 只在首失败与每 50 次打印：200ms 事件广播失败是常态（BLE 未连），
        // 逐条打印会以 5 行/秒刷屏淹没关键诊断日志。
        if ((s_fail_count++ % 50) == 0) {
            IJPD_LOGW(kTag, "ble send dropped len=%u count=%u", static_cast<unsigned>(len),
                      static_cast<unsigned>(s_fail_count));
        }
    }
    return result;
}

Err PrinterApp::ble_data_packet(void* user, const uint8_t* data, size_t len) noexcept {
    return PrintService::ble_data_packet(&PrintService::instance(), data, len);
}

Err PrinterApp::ble_data_hello_ack(void* user, uint32_t token,
                                   uint16_t packet_bytes) noexcept {
    return static_cast<PrinterApp*>(user)->ble_.sendDataHelloAck(token, packet_bytes);
}

Err PrinterApp::ble_data_packet_ack(void* user, uint16_t packet_index) noexcept {
    return static_cast<PrinterApp*>(user)->ble_.sendDataPacketAck(packet_index);
}


void PrinterApp::mqtt_feed(void* user, const char* data, size_t len) noexcept {
    auto* self = static_cast<PrinterApp*>(user);
    self->plane_.feed(ControlPlane::kChannelMqtt,
                      reinterpret_cast<const uint8_t*>(data), len,
                      task_layout::now_ms());
}

Err PrinterApp::mqtt_send(void* user, const uint8_t* data, size_t len) noexcept {
    return static_cast<PrinterApp*>(user)->mqtt_.publish_event(
        reinterpret_cast<const char*>(data), len);
}

bool PrinterApp::data_accept(void* user, int fd, const char* peer) noexcept {
    (void)user;
    return PrintService::data_accept(&PrintService::instance(), fd, peer);
}

bool PrinterApp::raw_accept(void* user, int fd, const char* peer) noexcept {
    return PrintService::raw_accept(&PrintService::instance(), fd, peer);
}

// ---------------------------------------------------------------- 启动

Err PrinterApp::start() noexcept {
#if !defined(IJPD_AIRPRINT_ENABLED)
    if (config_.services.airprint) {
        IJPD_LOGW(kTag, "airprint ignored: this image was built with AIRPRINT_ENABLE=OFF");
        config_.services.airprint = false;
    }
#endif
    // 1) PSRAM 内存（失败不致命：打印能力保持关闭，控制通道照常工作）
    const Err me = mem_.init();
    if (me != Err::OK) {
        IJPD_LOGE(kTag, "PSRAM init failed (%s) - printing disabled", err_name(me));
    }

    // 2) 设备标识（efuse MAC）
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(device_id_, sizeof(device_id_), "IJPD-%02X%02X%02X", mac[3], mac[4],
             mac[5]);
    // mDNS 广播推迟到 Wi-Fi 就绪后(tcp_tick 惰性启动,见 tcp_tick)
#if defined(IJPD_AIRPRINT_ENABLED)
    if (config_.services.airprint) {
        char lower[9] = {};
        for (int i = 0; i < 6 && device_id_[5 + i]; ++i) {
            lower[i] = static_cast<char>(tolower(device_id_[5 + i]));
        }
        char hostname[24] = {};
        snprintf(hostname, sizeof(hostname), "ijpd-%s.local", lower);
        const int uri_length = snprintf(airprint_printer_uri_,
                                        sizeof(airprint_printer_uri_),
                                        "ipp://%s/ipp/print", hostname);
        if (uri_length < 0 || static_cast<size_t>(uri_length) >= sizeof(airprint_printer_uri_)) {
            return Err::INVALID_ARGUMENT;
        }
        const int info_length = snprintf(airprint_more_info_url_,
                                         sizeof(airprint_more_info_url_),
                                         "http://%s/", hostname);
        if (info_length < 0 || static_cast<size_t>(info_length) >=
                                    sizeof(airprint_more_info_url_)) {
            return Err::INVALID_ARGUMENT;
        }
        airprint_capabilities_.enabled = true;
        airprint_capabilities_.ipp_port = config_.airprint.port;
        airprint_capabilities_.printer_uri = airprint_printer_uri_;
        airprint_capabilities_.printer_more_info =
            config_.airprint.printer_more_info != nullptr
                ? config_.airprint.printer_more_info
                : airprint_more_info_url_;
        airprint_capabilities_.printer_name = config_.airprint.printer_name;
        airprint_capabilities_.make_and_model = config_.airprint.make_and_model;
        airprint_capabilities_.printer_info = config_.airprint.printer_info;
        airprint_capabilities_.printer_location = config_.airprint.printer_location;
        airprint_capabilities_.media_keyword = config_.airprint.media_keyword;
        airprint_capabilities_.document_format = config_.airprint.document_format;
        airprint_capabilities_.urf_supported = config_.airprint.urf_supported;
        airprint_capabilities_.dpi_x = config_.airprint.dpi_x;
        airprint_capabilities_.dpi_y = config_.airprint.dpi_y;
        airprint_capabilities_.color_supported = config_.airprint.color_supported;
        airprint_capabilities_.duplex_supported = config_.airprint.duplex_supported;
        airprint_capabilities_.accepting_jobs = config_.airprint.accept_print_jobs;
    }
#endif

#if defined(IJPD_STEPPER_GPIO_TEST_ENABLED)
    const Err stepper_gpio_result = tmc2209_stepper_.begin();
    if (stepper_gpio_result != Err::OK) {
        IJPD_LOGE(kTag, "TMC2209 GPIO init failed: %s", err_name(stepper_gpio_result));
    }
#endif

    if (config_.services.escpos_raw_tcp &&
        (config_.profile == nullptr ||
         !has_mode(config_.profile->data_modes, DataMode::EscPos))) {
        IJPD_LOGW(kTag, "escpos raw disabled: profile does not support escpos");
        config_.services.escpos_raw_tcp = false;
    }

    di_ = DeviceInfo{};
    di_.device_id = device_id_;
    di_.model = config_.device_model;
    di_.fw_version = config_.fw_version;
    di_.hal_mode = "mock";
    di_.profile = config_.profile;  // 中间件 Profile
    di_.psram_available = mem_.psram_available;
    di_.psram_sizes_valid = mem_.psram_available;
    di_.print_width_um = config_.profile != nullptr ? config_.profile->print_width_um : 0;
    di_.cap_paper_feed = true;   // Mock/配置的走纸实现
    di_.cap_stepper_hardware_test = false;
#if defined(IJPD_STEPPER_GPIO_TEST_ENABLED)
    di_.cap_stepper_hardware_test = tmc2209_stepper_.supports_diagnostic_pulses();
    if (di_.cap_stepper_hardware_test) {
        ESP_LOGI(kTag, "TMC2209 pulse test GPIO ready: X STEP/DIR/EN=4/5/6; "
                       "Y STEP/DIR/EN=7/15/16; EN held high");
    }
#endif
    di_.cap_cutter = (config_.profile != nullptr) && config_.profile->has_cutter;
    di_.cap_mock_print = true;
    di_.services = config_.services;
    di_.escpos_raw_tcp_port = config_.services.escpos_raw_tcp
                                  ? config_.escpos_raw_tcp_port
                                  : 0;

    // 3) 打印编排服务（Mock HAL）
    const Err de = DisplayService::instance().start();
    if (de != Err::OK) {
        IJPD_LOGW(kTag, "display start failed (%s) - 打印不受影响", err_name(de));
    }
    PrintService& svc = PrintService::instance();
    svc.set_profile(config_.profile);
    PrinterHalBundle active_hal_bundle = hal_bundle_;
#if defined(IJPD_STEPPER_GPIO_TEST_ENABLED)
    active_hal_bundle.stepper = &tmc2209_stepper_;
#endif
    svc.set_hal_bundle(active_hal_bundle);
    svc.set_mqtt_context(config_.mqtt_base_topic, device_id_);
    svc.set_ble_data_callbacks(this, ble_data_hello_ack, ble_data_packet_ack);
    const Err se = svc.start(&mem_, &plane_);
    if (se != Err::OK) {
        IJPD_LOGE(kTag, "print service start failed: %s", err_name(se));
        // 打印能力降级，控制通道继续
    }

    // 4) 路由能力（打印=PSRAM 可用；走纸=当前 HAL；切纸=Profile）
    const bool print_ok = (se == Err::OK) && mem_.psram_available;
    const bool cutter_ok = (config_.profile != nullptr) && config_.profile->has_cutter;
    Capabilities runtime_capabilities{print_ok, se == Err::OK, cutter_ok,
                                      false, config_.services.ble};
    runtime_capabilities.stepper_hw_test_supported = di_.cap_stepper_hardware_test;
    di_.cap_stepper_hardware_test = runtime_capabilities.stepper_hw_test_supported;
    router_.set_capabilities(runtime_capabilities);
    router_.set_profile(config_.profile);
    CommandRouter::Hooks hooks;
    hooks.user = this;
    hooks.get_device_info = hook_device_info;
    hooks.start_provisioning = hook_start_provisioning;
    hooks.get_print_status = hook_print_status;
    hooks.start_print = hook_start_print;
    hooks.cancel_print = hook_cancel_print;
    hooks.pause_print = hook_pause_print;
    hooks.resume_print = hook_resume_print;
    hooks.feed_paper = hook_feed_paper;
    hooks.stepper_hw_test = hook_stepper_hw_test;
    hooks.configure_wifi = hook_configure_wifi;
    hooks.cut_paper = hook_cut_paper;
    router_.set_hooks(hooks);

    // 4) 控制面
    const Err pe = plane_.init(&router_);
    if (pe != Err::OK) return pe;

    // 5) BLE sink（通道 2）
    plane_.set_sink(ControlPlane::kChannelBle, {this, ble_send});

    // 6) Wi-Fi / 网络栈（必须先于 TCP 服务器：esp_netif_init 在此触发）
    const bool network_needed = config_.services.wifi || config_.services.ijpd_tcp ||
                                config_.services.escpos_raw_tcp || config_.services.mqtt ||
                                config_.services.airprint;
    Err e = network_needed ? wifi_.start() : Err::OK;
    if (e != Err::OK) {
        IJPD_LOGW(kTag, "wifi start failed (%s) - BLE channel still available",
                  err_name(e));
    }

#if defined(IJPD_AIRPRINT_ENABLED)
    // Start the AirPrint HTTP listener before the other TCP/BLE services use
    // internal RAM. It is independent of STA association; DNS-SD waits until
    // an interface has a usable IP address.
    queue_airprint_start_();
#endif

    // 7) 控制服务器（注册 TCP sink 0/1 + 空闲钩子）
    ControlTcpServer::Host tcp_host;
    tcp_host.user = this;
    tcp_host.feed = tcp_feed;
    tcp_host.tick = tcp_tick;
    tcp_host.on_channel_closed = tcp_channel_closed;
    tcp_host.register_sink = tcp_register_sink;
    if (config_.services.ijpd_tcp) {
        e = ctl_tcp_.start(cfg::CONTROL_TCP_PORT, tcp_host);
        if (e != Err::OK) {
            IJPD_LOGE(kTag, "control tcp start failed: %s", err_name(e));
            return e;
        }
    }

    if (config_.services.escpos_raw_tcp) {
        e = raw_tcp_.start(config_.escpos_raw_tcp_port, raw_accept, this);
        if (e != Err::OK) {
            IJPD_LOGE(kTag, "raw tcp start failed: %s", err_name(e));
            return e;
        }
    }

    // 8) 数据服务器（策略委托打印服务：仅任务等待握手时接受）
    if (config_.services.ijpd_tcp) {
        e = data_tcp_.start(cfg::DATA_TCP_PORT, data_accept, this);
        if (e != Err::OK) {
            IJPD_LOGE(kTag, "data tcp start failed: %s", err_name(e));
            return e;
        }
    }

    // 9) BLE
    BleControlServer::Host ble_host;
    ble_host.user = this;
    ble_host.feed = ble_feed;
    ble_host.send = ble_send;
    ble_host.data_packet = ble_data_packet;
    if (config_.services.ble) {
        e = ble_.start(config_.ble_name, ble_host);
        if (e != Err::OK) {
            IJPD_LOGE(kTag, "ble start failed: %s", err_name(e));
            return e;
        }
    }

#if defined(IJPD_AIRPRINT_ENABLED)
    // Retry an early listener-start failure after the remaining boot-time
    // services have initialized; the HTTP listener is allowed to be parallel,
    // while Bonjour registration is gated on network readiness.
    queue_airprint_start_();
#endif

    if (config_.services.mqtt) {
        MqttAdapter::Host mqtt_host;
        mqtt_host.user = this;
        mqtt_host.on_command = mqtt_feed;
        mqtt_host.on_chunk = PrintService::mqtt_chunk;
        mqtt_host.on_disconnected = PrintService::mqtt_disconnected;
        e = mqtt_.start(config_.mqtt_uri, config_.mqtt_base_topic, device_id_, mqtt_host);
        if (e != Err::OK) {
            IJPD_LOGE(kTag, "mqtt start failed: %s", err_name(e));
            return e;
        }
        plane_.set_sink(ControlPlane::kChannelMqtt, {this, mqtt_send});
    }

    if (!config_.services.ijpd_tcp &&
        (config_.services.ble || config_.services.wifi ||
         config_.services.escpos_raw_tcp || config_.services.mqtt ||
         config_.services.airprint)) {
        service_tick_running_ = true;
        e = task_layout::spawn("app_tick", service_tick_task_, this, 0,
                               task_layout::kPrioCtrl, 3072);
        if (e != Err::OK) {
            service_tick_running_ = false;
            return e;
        }
    }

    IJPD_LOGI(kTag, "started: device=%s fw=%s psram=%s", device_id_, config_.fw_version,
              mem_.psram_available ? "ok" : "unavailable");
    return Err::OK;
}

}  // namespace ijpd

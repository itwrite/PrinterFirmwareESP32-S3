// ============================================================================
// printer_app.h —— 应用组装（Phase 5）
//
// 职责：初始化 PSRAM 内存 → 配置路由能力与钩子 → 汇入控制面（ControlPlane）
// → 启动控制 TCP / 数据 TCP / BLE / Wi-Fi。
//
// Phase 5 能力状态（诚实上报）：
//   start_print/print → UNSUPPORTED（打印流水线在 Phase 6 接入）
//   feed_paper / cut_paper → UNSUPPORTED（HAL 未接入）
//   get_device_info / get_print_status / cancel_print → 可用
// ============================================================================
#ifndef IJPD_APP_PRINTER_APP_H
#define IJPD_APP_PRINTER_APP_H

#include "app/control_plane.h"
#include "app/device_info.h"
#include "app/print_service.h"
#include "core/command_router.h"
#include "core/printer_config.h"
#include "platform_esp/ble_control_server.h"
#include "platform_esp/control_tcp_server.h"
#include "platform_esp/data_tcp_server.h"
#include "platform_esp/raw_tcp_server.h"
#include "platform_esp/mqtt_adapter.h"
#include "platform_esp/psram_allocator.h"
#include "platform_esp/wifi_manager.h"
#if defined(IJPD_STEPPER_GPIO_TEST_ENABLED)
#include "printer_hal/tmc2209_stepper_hal.h"
#endif
#if defined(IJPD_AIRPRINT_ENABLED)
#include "airprint_esp/airprint_probe.h"
#endif

namespace ijpd {

class PrinterApp {
public:
    static Err hook_pause_print(void* user, JsonWriter& w) noexcept;
    static Err hook_resume_print(void* user, JsonWriter& w) noexcept;
    static PrinterApp& instance() noexcept;  // 单例（app_main 静态持有）

    Err start() noexcept;

    // 兼容旧调用：只注入 Profile，其余服务保持默认关闭。
    void set_profile(const PrintProfile* profile) noexcept { config_.profile = profile; }
    // 注入完整打印机配置；未声明的服务默认不启动。
    void set_config(const PrinterConfig* config) noexcept;
    // 注入非 owning HAL；必须在 start() 前调用。
    void set_hal_bundle(const PrinterHalBundle& bundle) noexcept;

private:
    PrinterApp() noexcept = default;
    PrinterConfig config_{};
    PrinterHalBundle hal_bundle_{};
    volatile bool wifi_restart_pending_ = false;
    volatile uint32_t wifi_restart_deadline_ms_ = 0;

    // Router 钩子（结果写入）
    static Err hook_device_info(void* user, JsonWriter& w) noexcept;
    static Err hook_start_provisioning(void* user, JsonWriter& w) noexcept;
    static Err hook_print_status(void* user, JsonWriter& w) noexcept;
    static Err hook_start_print(void* user, const StartPrintParams& p, JsonWriter& w) noexcept;
    static Err hook_cancel_print(void* user, const CancelPrintParams& p, JsonWriter& w) noexcept;
    static Err hook_feed_paper(void* user, const FeedPaperParams& p, JsonWriter& w) noexcept;
    static Err hook_stepper_hw_test(void* user, const StepperTestParams& p, JsonWriter& w) noexcept;
    static Err hook_configure_wifi(void* user, const ConfigureWifiParams& p,
                                   JsonWriter& w) noexcept;
    static Err hook_cut_paper(void* user, JsonWriter& w) noexcept;

    // ControlTcpServer Host 适配
    static void tcp_feed(void* user, int ch, const uint8_t* data, size_t len) noexcept;
    static void tcp_tick(void* user) noexcept;
    static void service_tick_task_(void* user) noexcept;
    void tick_services_() noexcept;
#if defined(IJPD_AIRPRINT_ENABLED)
    static void airprint_start_task_(void* user) noexcept;
    void queue_airprint_start_() noexcept;
    void start_airprint_mdns_if_ready_() noexcept;
#endif
    static void tcp_channel_closed(void* user, int ch) noexcept;
    static void tcp_register_sink(void* user, int ch, void* sink_user,
                                  ControlTcpServer::SendFn send) noexcept;

    // BleControlServer Host 适配
    static void ble_feed(void* user, const uint8_t* data, size_t len) noexcept;
    static Err ble_send(void* user, const uint8_t* data, size_t len) noexcept;
    static Err ble_data_packet(void* user, const uint8_t* data, size_t len) noexcept;
    static Err ble_data_hello_ack(void* user, uint32_t token,
                                  uint16_t packet_bytes) noexcept;
    static Err ble_data_packet_ack(void* user, uint16_t packet_index) noexcept;
    static void mqtt_feed(void* user, const char* data, size_t len) noexcept;
    static Err mqtt_send(void* user, const uint8_t* data, size_t len) noexcept;

    // DataTcpServer 策略：Phase 5 无任务等待，一律拒绝
    static bool data_accept(void* user, int fd, const char* peer) noexcept;
    static bool raw_accept(void* user, int fd, const char* peer) noexcept;

    CommandRouter router_;
    ControlPlane plane_;
    PlatformMemory mem_;
    WifiManager wifi_;
    ControlTcpServer ctl_tcp_;
    DataTcpServer data_tcp_;
    RawTcpServer raw_tcp_;
    MqttAdapter mqtt_;
    BleControlServer ble_;
#if defined(IJPD_AIRPRINT_ENABLED)
    airprint::AirPrintProbe airprint_probe_;
    airprint::AirPrintCapabilities airprint_capabilities_{};
    char airprint_printer_uri_[128] = {};
    char airprint_more_info_url_[128] = {};
#endif

    DeviceInfo di_{};
#if defined(IJPD_STEPPER_GPIO_TEST_ENABLED)
    Tmc2209StepperHal tmc2209_stepper_{};
#endif
    char device_id_[16] = {0};
    bool mdns_started_ = false;  // Wi-Fi 就绪后惰性启动(tcp_tick 重试)
#if defined(IJPD_AIRPRINT_ENABLED)
    volatile bool airprint_started_ = false;
    bool airprint_mdns_started_ = false;
    volatile bool airprint_start_queued_ = false;
    uint64_t airprint_retry_after_ms_ = 0;
    uint64_t airprint_mdns_retry_after_ms_ = 0;
#endif
    volatile bool service_tick_running_ = false;
};

}  // namespace ijpd

#endif  // IJPD_APP_PRINTER_APP_H

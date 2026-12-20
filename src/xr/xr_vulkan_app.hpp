#pragma once

#ifndef XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_GRAPHICS_API_VULKAN
#endif

#include "common.hpp"
#include "options.hpp"
#include "xr/controller_aim.hpp"
#include "video/ffmpeg_vulkan_device.hpp"
#include "video/vulkan_video_probe.hpp"

#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

// OpenXR 1.0 headers (Ubuntu 24.04) have only XR_CURRENT_API_VERSION.
// 1.1 headers name the same value XR_API_VERSION_1_0.
#ifndef XR_API_VERSION_1_0
#define XR_API_VERSION_1_0 XR_MAKE_VERSION(1, 0, XR_VERSION_PATCH(XR_CURRENT_API_VERSION))
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vrp {

struct SwapchainImage {
  XrSwapchainImageVulkan2KHR xr_image{};
  VkImageView view = VK_NULL_HANDLE;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
};

struct ViewSwapchain {
  XrSwapchain handle = XR_NULL_HANDLE;
  int32_t width = 0;
  int32_t height = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;
  std::vector<SwapchainImage> images;
};

// Thin OpenXR + Vulkan session used by all VRP apps.
class XrVulkanApp {
 public:
  XrVulkanApp();
  ~XrVulkanApp();

  XrVulkanApp(const XrVulkanApp&) = delete;
  XrVulkanApp& operator=(const XrVulkanApp&) = delete;

  void init();
  /**
   * OpenXR + Vulkan bring-up. Reports progress; aborts when cancel becomes true
   * (e.g. between xrGetSystem retries). Throws std::runtime_error on failure.
   */
  void init(std::atomic<bool>* cancel, const std::function<void(const std::string&)>& progress = {});
  /**
   * Tear down OpenXR + Vulkan on the creating thread.
   * Order: XR objects → VkDevice → VkInstance while the runtime is still alive,
   * so the compositor can release the NVIDIA client. Host stops Monado after join.
   * Equivalent to shutdown_device() + destroy_vk_instance().
   */
  void shutdown();
  /**
   * Destroy XR objects and VkDevice. Leaves VkInstance for destroy_vk_instance()
   * so the Host can overlap independent teardown with the slow ICD release.
   */
  void shutdown_device();
  /** vkDestroyInstance while the runtime is still alive. Call after shutdown_device(). */
  void destroy_vk_instance();
  /**
   * Empty submits on graphics + video-decode queues (PowerMizer AUTO wake).
   * Call while VkDevice / VkVideoSession still exist — before decoder.close /
   * DestroyDevice — so NVIDIA's video thread can finish before DestroyInstance.
   */
  void kick_queues_for_teardown(int rounds = 20, int interval_ms = 50);

  /** Must be set before init(). Defaults: Oculus Touch + right hand. */
  void set_controller_prefs(ControllerProfile profile, ControllerHand hand);

  // Returns false when the session should exit.
  bool pump_events();
  bool is_session_running() const { return session_running_; }
  bool is_session_focused() const { return session_focused_; }

  /** Unblock xrWaitFrame from another thread (window close / disconnect). */
  void request_exit();
  bool exit_requested() const { return exit_requested_.load(std::memory_order_acquire); }
  /**
   * Cooperative close: RequestExitSession + poll STOPPING → EndSession without
   * xrWaitFrame. Call from the XR thread when xr_stop_ is set.
   */
  void finish_exit();

  struct FrameInfo {
    XrTime display_time = 0;
    XrDuration display_period = 0;
    XrSpaceLocation head{};
    std::array<XrView, 2> views{};
    uint32_t view_count = 0;
  };

  // Begin frame; fills views. Returns false if nothing to render this tick.
  bool begin_frame(FrameInfo& out);
  void end_frame(const FrameInfo& info, const std::vector<XrCompositionLayerBaseHeader*>& layers);

  XrInstance instance() const { return instance_; }
  XrSession session() const { return session_; }
  XrSpace app_space() const { return app_space_; }
  VkInstance vk_instance() const { return vk_instance_; }
  VkDevice device() const { return device_; }
  VkPhysicalDevice physical_device() const { return physical_device_; }
  VkQueue queue() const { return queue_; }
  /** Second queue of the graphics family when the device has one. BC7 must not use `queue()`. */
  VkQueue compute_queue() const { return compute_queue_ ? compute_queue_ : queue_; }
  uint32_t queue_family() const { return queue_family_index_; }
  VkCommandPool command_pool() const { return command_pool_; }
  VkRenderPass color_pass() const { return color_pass_; }
  std::mutex& queue_mutex() { return queue_mu_; }
  bool external_memory_fd() const { return external_memory_fd_; }
  /** VK_EXT_external_memory_dma_buf and VK_EXT_image_drm_format_modifier are enabled. */
  bool dma_buf_import() const { return dma_buf_import_; }
  /** Log VK_ERROR_DEVICE_LOST (+ VK_EXT_device_fault details when enabled). */
  void report_if_device_lost(VkResult result) const;
  /** Phase 0/1: FFmpeg Vulkan Video feasibility + whether decode exts/queues are on the XR device. */
  const VulkanVideoProbe& vulkan_video_probe() const { return vulkan_video_probe_; }
  /** True when this VkDevice enabled Video Decode extensions + a decode queue (Phase 1). */
  bool video_decode_ready() const { return video_decode_ready_; }
  VkQueue video_decode_queue() const { return video_decode_queue_; }
  uint32_t video_decode_queue_family() const { return video_decode_queue_family_; }
  /** Phase 2: FFmpeg AVVulkanDeviceContext wrapping this XR device (null if inject failed). */
  FfmpegVulkanDevice* ffmpeg_vulkan_device() { return ffmpeg_vulkan_ ? ffmpeg_vulkan_.get() : nullptr; }
  const FfmpegVulkanDevice* ffmpeg_vulkan_device() const {
    return ffmpeg_vulkan_ ? ffmpeg_vulkan_.get() : nullptr;
  }
  /**
   * Drop FFmpeg hwctx (av_malloc ext list) without destroying the VkDevice.
   * Host calls this before detaching a stuck XR thread so LSAN does not see the
   * create_vulkan → av_malloc leak after process exit. Thread-safe vs shutdown().
   */
  void drop_ffmpeg_hwctx();
  const std::vector<ViewSwapchain>& swapchains() const { return swapchains_; }
  std::vector<ViewSwapchain>& swapchains() { return swapchains_; }

  // Place LOCAL origin at current head (yaw+position). Call after a successful begin_frame.
  // False when the session or the head pose is not ready.
  bool recenter();
  /** Auto-recenter once when head tracking first becomes valid (session focus). */
  bool maybe_init_tracking_origin();
  XrTime last_display_time() const { return last_display_time_; }

  struct XrStatus {
    std::string system_name;
    uint32_t vendor_id = 0;
    std::string session_state;
    bool session_running = false;
    bool focused = false;
    bool tracking_valid = false;
    int view_width = 0;
    int view_height = 0;
    double display_hz = 0.0;
    double app_frame_ms = 0.0;
    std::string sync_note;
    bool refresh_rate_ext = false;
    std::string refresh_rates;  // e.g. "90, 120" when OpenXR can switch
    std::string controller_profile;  // active left/right interaction profiles
    std::string controller_pref;     // user selection summary
  };
  XrStatus status() const;
  void note_frame_ms(double ms) { last_frame_ms_ = ms; }

  /** XR_FB_display_refresh_rate available on this runtime. */
  bool has_display_refresh_rate_ext() const { return refresh_rate_ext_; }
  /** Supported rates (Hz), empty if extension unavailable / session not ready. */
  std::vector<float> list_display_refresh_rates() const;
  /** Current rate from extension, or 0 if unknown. */
  float current_display_refresh_rate() const;
  /**
   * Request a display refresh rate (OpenXR). hz<=0 → highest supported.
   * Returns true if the runtime accepted the request (not a guarantee of switch).
   */
  bool request_display_refresh_rate(float hz);
  /** Stored preference applied when the session becomes READY (and on request). */
  void set_preferred_display_refresh_hz(float hz);

  // Action polling (optional; safe if actions failed to init).
  struct InputState {
    bool play_toggle = false;
    bool seek_back = false;
    bool seek_forward = false;
    bool seek_back_held = false;
    bool seek_forward_held = false;
    /** True while seek key-repeat is active (after initial delay, until release). */
    bool seek_scrubbing = false;
    bool recenter = false;
    // HMD UI / pad
    float stick_x = 0.f;
    float stick_y = 0.f;
    /** Right stick. +x right, +y up. */
    float stick_rx = 0.f;
    float stick_ry = 0.f;
    bool confirm = false;
    bool confirm_held = false;  // A / confirm level
    bool back = false;
    bool back_held = false;  // B / back button level
    bool menu_toggle = false;
    /** Y / △. Flat seat preset cycle when applicable. */
    bool flat_scale = false;
    /** Right stick click (R3). Clears stick look offset. */
    bool view_reset = false;
    /** Left / right trigger held (L2 / R2). */
    bool l2_held = false;
    bool r2_held = false;
    /** OpenXR controller profile is active on either hand. */
    bool vr_controller = false;
    bool laser_held = false;
    bool grip_held = false;
    bool grip_pressed = false;
    bool circle_pressed = false;
    bool cross_pressed = false;
  };
  InputState poll_actions();
  /** Aim pose in app space. 3DoF controllers get a head-relative arm position. */
  ControllerAimState locate_controller_aim(XrTime display_time, const XrSpaceLocation& head,
                                           const HudPlaneLayout* hud);

 private:
  void create_instance();
  void create_instance(std::atomic<bool>* cancel, const std::function<void(const std::string&)>& progress);
  void create_vulkan(std::atomic<bool>* cancel, const std::function<void(const std::string&)>& progress);
  void create_session();
  void create_spaces();
  void create_swapchains();
  void create_actions();
  void destroy_swapchains();
  void load_refresh_rate_extensions();
  bool apply_preferred_refresh_rate();

  XrInstance instance_ = XR_NULL_HANDLE;
  XrSystemId system_ = XR_NULL_SYSTEM_ID;
  XrSession session_ = XR_NULL_HANDLE;
  XrSpace app_space_ = XR_NULL_HANDLE;     // may be offset after recenter
  XrSpace local_space_ = XR_NULL_HANDLE;   // persistent identity LOCAL (recenter base)
  XrSpace view_space_ = XR_NULL_HANDLE;

  bool session_running_ = false;
  std::atomic<bool> exit_requested_{false};
  /** destroy_vk_instance() / full shutdown completed (also from destructor). */
  std::atomic<bool> shutdown_done_{false};
  /** shutdown_device() completed (may still have pending_vk_instance_). */
  std::atomic<bool> device_shutdown_done_{false};
  /** Set by shutdown_device(); consumed by destroy_vk_instance(). */
  VkInstance pending_vk_instance_ = VK_NULL_HANDLE;
  bool session_focused_ = false;
  bool tracking_valid_ = false;
  bool tracking_origin_inited_ = false;
  XrSessionState session_state_ = XR_SESSION_STATE_UNKNOWN;
  std::string system_name_;
  uint32_t vendor_id_ = 0;

  VkInstance vk_instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  VkQueue compute_queue_ = VK_NULL_HANDLE;
  uint32_t queue_family_index_ = 0;
  VkCommandPool command_pool_ = VK_NULL_HANDLE;
  VkRenderPass color_pass_ = VK_NULL_HANDLE;
  std::mutex queue_mu_;
  bool external_memory_fd_ = false;
  bool dma_buf_import_ = false;
  bool device_fault_ext_ = false;
  PFN_vkGetDeviceFaultInfoEXT pfn_get_device_fault_ = nullptr;
  VulkanVideoProbe vulkan_video_probe_{};
  bool video_decode_ready_ = false;
  VkQueue video_decode_queue_ = VK_NULL_HANDLE;
  uint32_t video_decode_queue_family_ = UINT32_MAX;
  std::vector<std::string> enabled_dev_exts_;
  /** Serializes ffmpeg_vulkan_ reset vs Host drop_ffmpeg_hwctx (detach path). */
  std::mutex ffmpeg_mu_;
  std::unique_ptr<FfmpegVulkanDevice> ffmpeg_vulkan_;

  std::vector<ViewSwapchain> swapchains_;
  std::array<XrViewConfigurationView, 2> config_views_{};

  XrTime last_display_time_ = 0;
  XrDuration last_display_period_ = 0;
  double last_frame_ms_ = 0.0;

  // XR_FB_display_refresh_rate (optional)
  bool refresh_rate_ext_ = false;
  float preferred_refresh_hz_ = 0.f;  // 0 = auto (highest)
  float ext_display_hz_ = 0.f;       // last known from get/event
  PFN_xrEnumerateDisplayRefreshRatesFB pfn_enumerate_refresh_rates_ = nullptr;
  PFN_xrGetDisplayRefreshRateFB pfn_get_refresh_rate_ = nullptr;
  PFN_xrRequestDisplayRefreshRateFB pfn_request_refresh_rate_ = nullptr;

  // Actions
  XrActionSet action_set_ = XR_NULL_HANDLE;
  XrAction play_action_ = XR_NULL_HANDLE;
  XrAction seek_back_action_ = XR_NULL_HANDLE;
  XrAction seek_fwd_action_ = XR_NULL_HANDLE;
  XrAction recenter_action_ = XR_NULL_HANDLE;
  XrAction navigate_action_ = XR_NULL_HANDLE;  // VECTOR2
  XrAction look_action_ = XR_NULL_HANDLE;      // VECTOR2, right stick when it is not navigate
  XrAction confirm_action_ = XR_NULL_HANDLE;
  XrAction back_action_ = XR_NULL_HANDLE;
  XrAction menu_toggle_action_ = XR_NULL_HANDLE;
  XrAction flat_scale_action_ = XR_NULL_HANDLE;
  XrAction view_reset_action_ = XR_NULL_HANDLE;
  XrAction l2_action_ = XR_NULL_HANDLE;
  XrAction r2_action_ = XR_NULL_HANDLE;
  XrAction trigger_float_action_ = XR_NULL_HANDLE;
  XrAction cross_action_ = XR_NULL_HANDLE;
  XrAction grip_bool_action_ = XR_NULL_HANDLE;
  XrAction grip_float_action_ = XR_NULL_HANDLE;
  XrAction aim_pose_action_ = XR_NULL_HANDLE;
  XrSpace aim_space_left_ = XR_NULL_HANDLE;
  XrSpace aim_space_right_ = XR_NULL_HANDLE;
  XrPath hand_left_path_ = XR_NULL_PATH;
  XrPath hand_right_path_ = XR_NULL_PATH;
  XrPath head_path_ = XR_NULL_PATH;
  bool psvr2_interaction_ = false;
  bool actions_ready_ = false;
  std::string logged_controller_profile_;
  ControllerProfile controller_profile_ = ControllerProfile::Auto;
  ControllerHand controller_hand_ = ControllerHand::Right;
  ControllerHand active_hand() const;
  bool hand_profile_active(const char* top_level) const;
  std::string active_controller_profile() const;

  // LB/RB-equivalent seek: keyboard-style hold repeat
  bool seek_back_held_ = false;
  bool seek_fwd_held_ = false;
  bool seek_back_repeating_ = false;
  bool seek_fwd_repeating_ = false;
  std::chrono::steady_clock::time_point seek_back_next_{};
  std::chrono::steady_clock::time_point seek_fwd_next_{};

  // Options / menu: long = VR menu (same timing as gamepad Options).
  bool menu_btn_down_ = false;
  bool menu_long_fired_ = false;
  std::chrono::steady_clock::time_point menu_down_at_{};
  bool trigger_float_was_down_ = false;
  bool grip_was_down_ = false;
};

}  // namespace vrp

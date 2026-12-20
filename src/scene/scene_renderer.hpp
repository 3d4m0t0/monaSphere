#pragma once

#include "options.hpp"
#include "video/video_decoder.hpp"
#include "xr/controller_aim.hpp"
#include "xr/xr_vulkan_app.hpp"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <vector>

namespace vrp {

class SceneRenderer {
 public:
  void init(XrVulkanApp& app, const std::string& shader_dir);
  void shutdown();

  void set_projection(ProjectionMode mode, StereoLayout stereo, float flat_fov_deg, float distance);
  /** VR content pose (grab). Identity = default placement. */
  void set_screen_pose(const XrPosef& pose) { screen_pose_ = pose; }
  XrPosef screen_pose() const { return screen_pose_; }
  /** 180/360 sphere radius in meters (distance cycle). */
  void set_sphere_radius(float radius_m);
  float sphere_radius() const { return sphere_radius_; }
  ProjectionMode projection_mode() const { return mode_; }
  /** Content width/height for Flat screen sizing (default 16:9). */
  void set_content_aspect(float width_over_height);
  void set_texture(VkImageView view, VkSampler sampler);
  /** RGBA video that is still gamma-encoded (e.g. FSR1 output). Linearized like NV12. */
  void set_texture_gamma(VkImageView view, VkSampler sampler);
  void set_nv12_texture(VkImageView y, VkImageView uv, VkSampler sampler, bool full_range = false);
  /** HUD panel (RGBA). Empty view clears overlay. */
  void set_hud_texture(VkImageView view, VkSampler sampler, bool visible);
  /** World size of the HUD quad (half-width meters, distance meters, height/width aspect). */
  void set_hud_layout(float half_width_m, float distance_m, float aspect_h_over_w = 0.f);
  HudPlaneLayout hud_layout() const {
    return {hud_half_w_, hud_distance_, hud_aspect_};
  }
  /** Controller laser + HUD cursor for the next render_frame (cleared each frame if not set). */
  void set_controller_aim(const ControllerAimState& aim);
  /** Wait for previous eye submit. Returns false on timeout (do not rewrite descriptors). */
  bool wait_previous_submit(uint64_t timeout_ns = 8'000'000ull);

  // Render both eye swapchains for the current frame; fills projection layers.
  void render_frame(XrVulkanApp& app, const XrVulkanApp::FrameInfo& frame,
                    std::vector<XrCompositionLayerProjectionView>& proj_views,
                    XrCompositionLayerProjection& layer);

 private:
  struct Vertex {
    float x, y, z;
    float u, v;
  };

  void create_pipelines(VkFormat format);
  void build_meshes();
  void create_descriptors();
  uint32_t find_memory(uint32_t bits, VkMemoryPropertyFlags flags) const;
  VkShaderModule load_shader(const std::string& path);
  void draw_view(uint32_t view_index, const XrView& view, ViewSwapchain& sc, uint32_t image_index,
                 VkCommandBuffer cmd);

  XrVulkanApp* app_ = nullptr;
  VkDevice device_ = VK_NULL_HANDLE;
  VkPhysicalDevice phys_ = VK_NULL_HANDLE;

  ProjectionMode mode_ = ProjectionMode::Flat;
  StereoLayout stereo_ = StereoLayout::Mono;
  float flat_fov_deg_ = 70.f;
  float distance_ = 4.f;
  float sphere_radius_ = 10.f;
  XrPosef screen_pose_{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
  float content_aspect_ = 16.f / 9.f;

  VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  VkDescriptorSet dset_ = VK_NULL_HANDLE;
  VkDescriptorSet hud_dset_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  VkPipeline pipeline_ = VK_NULL_HANDLE;
  VkShaderModule vert_ = VK_NULL_HANDLE;
  VkShaderModule frag_ = VK_NULL_HANDLE;

  VkBuffer vbo_quad_ = VK_NULL_HANDLE;
  VkDeviceMemory vbo_quad_mem_ = VK_NULL_HANDLE;
  VkBuffer vbo_beam_ = VK_NULL_HANDLE;
  VkDeviceMemory vbo_beam_mem_ = VK_NULL_HANDLE;
  VkBuffer vbo_sphere_ = VK_NULL_HANDLE;
  VkDeviceMemory vbo_sphere_mem_ = VK_NULL_HANDLE;
  VkBuffer ibo_sphere_ = VK_NULL_HANDLE;
  VkDeviceMemory ibo_sphere_mem_ = VK_NULL_HANDLE;
  uint32_t sphere_index_count_ = 0;

  VkImage solid_image_ = VK_NULL_HANDLE;
  VkDeviceMemory solid_mem_ = VK_NULL_HANDLE;
  VkImageView solid_view_ = VK_NULL_HANDLE;
  VkSampler solid_sampler_ = VK_NULL_HANDLE;
  VkDescriptorSet solid_dset_ = VK_NULL_HANDLE;

  std::vector<VkCommandBuffer> cmds_;
  std::string shader_dir_;
  bool nv12_ = false;
  bool nv12_full_range_ = false;
  bool rgba_gamma_ = false;  // FSR / CPU video: gamma RGB needing srgb_to_linear
  bool hud_visible_ = false;
  float hud_distance_ = 1.5f;
  float hud_half_w_ = 0.55f;
  float hud_aspect_ = 720.f / 1280.f;
  ControllerAimState aim_{};
  VkFence submit_fence_ = VK_NULL_HANDLE;
};

}  // namespace vrp

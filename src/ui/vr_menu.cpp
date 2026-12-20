#include "ui/vr_menu.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <pwd.h>
#include <unistd.h>

#include <utility>

namespace fs = std::filesystem;

namespace vrp {
namespace {

fs::path resolve_home() {
  if (const char* h = std::getenv("HOME"); h && *h) return fs::path(h);
  if (passwd* pw = getpwuid(getuid())) {
    if (pw->pw_dir && *pw->pw_dir) return fs::path(pw->pw_dir);
  }
  return fs::current_path();
}

void upsert_conf_key(const fs::path& conf, const std::string& key, const std::string& value) {
  std::error_code ec;
  fs::create_directories(conf.parent_path(), ec);
  const std::string prefix = key + "=";
  std::vector<std::string> lines;
  bool replaced = false;
  auto code_of = [](std::string line) {
    const auto hash = line.find('#');
    if (hash != std::string::npos) line.erase(hash);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.pop_back();
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    return line.substr(i);
  };
  {
    std::ifstream in(conf);
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty()) continue;
      const std::string code = code_of(line);
      if (code.rfind(prefix, 0) == 0) {
        if (!replaced) lines.push_back(prefix + value);
        replaced = true;
      } else {
        lines.push_back(line);
      }
    }
  }
  if (!replaced) lines.push_back(prefix + value);
  std::ofstream out(conf, std::ios::trunc);
  if (!out) return;
  for (const std::string& line : lines) out << line << '\n';
}

}  // namespace

bool VrMenu::is_video_ext(const fs::path& p) {
  auto e = p.extension().string();
  for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return e == ".mp4" || e == ".mkv" || e == ".mov" || e == ".webm" || e == ".avi" || e == ".m4v" ||
         e == ".ts" || e == ".m2ts" || e == ".wmv" || e == ".flv";
}

bool VrMenu::path_under(const fs::path& path, const fs::path& root) const {
  std::error_code ec;
  const fs::path a = fs::weakly_canonical(path, ec);
  const fs::path b = fs::weakly_canonical(root, ec);
  if (a.empty() || b.empty()) return false;
  auto ait = a.begin();
  auto bit = b.begin();
  for (; bit != b.end(); ++ait, ++bit) {
    if (ait == a.end() || *ait != *bit) return false;
  }
  return true;
}

void VrMenu::init(const fs::path& start_dir) {
  home_ = resolve_home();
  std::error_code ec;
  if (fs::is_directory(home_, ec)) {
    home_ = fs::weakly_canonical(home_, ec);
  }

  // Prefer last_dir only as the HomeTree entry point; boot always opens Roots.
  fs::path start = start_dir.empty() ? home_ : start_dir;
  if (fs::is_regular_file(start, ec)) start = start.parent_path();
  if (!fs::is_directory(start, ec)) start = home_;
  start = fs::weakly_canonical(start, ec);
  if (path_under(start, home_) || start == home_) {
    cwd_ = start;
  } else {
    cwd_ = home_;
  }

  place_ = Place::Roots;
  removable_root_.clear();
  load_volume();
  refresh_dir();
  bump();
}

void VrMenu::set_live_apps(std::vector<LiveApp> apps) {
  live_apps_ = std::move(apps);
  if (place_ == Place::Roots) refresh_dir();
  bump();
}

void VrMenu::set_desktop_apps(std::vector<DesktopApp> apps) {
  desktop_apps_ = std::move(apps);
  if (desktop_app_focus_ >= static_cast<int>(desktop_apps_.size())) desktop_app_focus_ = -1;
  if (place_ == Place::Roots || place_ == Place::AppsList || place_ == Place::AppTitles) refresh_dir();
  bump();
}

std::string VrMenu::entry_open_path(const Entry& e) const {
  if (!e.url.empty()) return e.url;
  return e.path.string();
}

void VrMenu::set_media(const std::string& path, double duration_sec) {
  media_path_ = path;
  if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) {
    const size_t q = path.find('?');
    const std::string noq = q == std::string::npos ? path : path.substr(0, q);
    const size_t slash = noq.find_last_of('/');
    media_name_ = (slash == std::string::npos) ? noq : noq.substr(slash + 1);
    if (media_name_.empty()) media_name_ = "DLNA";
  } else {
    media_name_ = fs::path(path).filename().string();
  }
  duration_sec_ = duration_sec;
  rate_ = 1.f;
  seek_bar_sec_ = 0;
  seek_target_sec_ = 0;
  seek_gliding_ = false;
  seek_glide_paint_ = false;
  seek_bar_hold_ = false;
  stick_seek_repeat_ = {};
  seek_max_band_hold_sec_ = 0.f;
  thumb_cover_sec_ = 0;
  thumb_bar_force_ = false;
  audio_tracks_.clear();
  audio_track_index_ = 0;
  bump();
}

void VrMenu::set_media_info(const std::string& video_codec, const std::string& res,
                            const std::string& fps, const std::string& bitrate,
                            const std::string& audio_codec, const std::string& audio_rate,
                            const std::string& audio_channels, const std::string& hwaccel,
                            const std::string& output_note) {
  info_video_codec_ = video_codec;
  info_res_ = res;
  info_fps_ = fps;
  info_bitrate_ = bitrate;
  info_audio_codec_ = audio_codec;
  info_audio_rate_ = audio_rate;
  info_audio_channels_ = audio_channels;
  info_hwaccel_ = hwaccel;
  info_output_note_ = output_note;
  bump();
}

void VrMenu::note_seek_bar(bool active) {
  std::lock_guard lock(mu_);
  if (visible_ || controls_visible_) {
    seek_bar_only_ = false;
    seek_bar_until_ = {};
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (active) seek_bar_until_ = now + std::chrono::seconds(2);
  seek_bar_only_ = thumb_bar_force_ || now < seek_bar_until_;
}

void VrMenu::set_thumb_bar_force(bool on) {
  if (thumb_bar_force_ == on) return;
  thumb_bar_force_ = on;
  bump();
}

void VrMenu::set_thumb_cover(double sec) {
  if (sec < 0) sec = 0;
  if (std::fabs(sec - thumb_cover_sec_) < 0.01) return;
  thumb_cover_sec_ = sec;
  bump();
}

double VrMenu::place_seek_bar(double sec) {
  const double limit = duration_sec_ > 0 ? duration_sec_ : 0;
  if (limit > 0) sec = std::clamp(sec, 0.0, limit);
  else if (sec < 0) sec = 0;
  seek_bar_sec_ = sec;
  seek_target_sec_ = sec;
  seek_gliding_ = false;
  seek_bar_hold_ = true;
  bump();
  return sec;
}


bool VrMenu::arm_seek_delta(double delta_sec, double& target_sec) {
  if (media_path_.empty() || std::fabs(delta_sec) < 0.001) return false;
  if (stick_seek_repeat_.dir == 0 && !seek_gliding_ && !seek_bar_hold_) seek_bar_sec_ = position_sec_;
  if (stick_seek_repeat_.dir == 0 && !seek_gliding_) seek_target_sec_ = seek_bar_sec_;
  const double limit = duration_sec_ > 0 ? duration_sec_ : 1.0e9;
  const double next = std::clamp(seek_target_sec_ + delta_sec, 0.0, limit);
  if (std::fabs(next - seek_target_sec_) < 0.001) return false;
  seek_bar_sec_ = next;
  seek_target_sec_ = next;
  seek_step_sec_ = std::fabs(delta_sec);
  seek_gliding_ = false;
  seek_bar_hold_ = true;
  target_sec = next;
  bump();
  return true;
}

void VrMenu::set_output_note(const std::string& output_note) {
  if (info_output_note_ == output_note) return;
  info_output_note_ = output_note;
  bump();
}

void VrMenu::set_playback(bool playing, double position_sec) {
  playing_ = playing;
  const double prev = position_sec_;
  position_sec_ = position_sec;
  const bool stick_busy = seek_gliding_ || stick_seek_repeat_.dir != 0;
  if (stick_busy) {
    seek_bar_hold_ = true;
    return;
  }
  const bool looped = duration_sec_ > 1.0 && prev > duration_sec_ * 0.5 && position_sec < 1.0;
  if (looped) {
    seek_bar_hold_ = false;
    seek_bar_sec_ = position_sec;
    bump();
    return;
  }
  // After a seek the decoder reports the previous keyframe, which is behind the bar.
  if (position_sec + 0.35 < seek_bar_sec_) {
    seek_bar_hold_ = true;
    bump();
    return;
  }
  if (seek_bar_hold_) {
    if (playing && position_sec + 0.05 >= seek_bar_sec_) {
      seek_bar_hold_ = false;
      seek_bar_sec_ = position_sec;
    }
    bump();
    return;
  }
  seek_bar_sec_ = position_sec;
  bump();
}

void VrMenu::set_volume(float v) {
  volume_ = std::clamp(v, 0.f, volume_cap_);
  bump();
}

void VrMenu::set_volume_cap(float linear_max) {
  volume_cap_ = linear_max >= 0.99f ? 1.f : 0.5f;
  volume_ = std::clamp(volume_, 0.f, volume_cap_);
  pick_volume_ = std::clamp(pick_volume_, 0.f, volume_cap_);
  bump();
}

void VrMenu::set_rate(float r) {
  rate_ = std::clamp(r, 0.5f, 20.f);
  bump();
}

void VrMenu::set_fsr(FsrMode m) {
  if (fsr_locked_) {
    fsr_ = FsrMode::Off;
    bump();
    return;
  }
  fsr_ = m;
  bump();
}

void VrMenu::set_fsr_locked(bool locked) {
  if (fsr_locked_ == locked) return;
  fsr_locked_ = locked;
  if (locked) fsr_ = FsrMode::Off;
  bump();
}

void VrMenu::save_last_dir() const {
  if (place_ != Place::HomeTree && place_ != Place::RemovableTree) return;
  if (cwd_.empty()) return;
  upsert_conf_key(user_conf_path(), "last_dir", cwd_.string());
}

std::filesystem::path VrMenu::load_last_dir() const {
  const fs::path conf = user_conf_path();
  std::ifstream in(conf);
  if (!in) return {};
  std::string line;
  while (std::getline(in, line)) {
    const auto hash = line.find('#');
    if (hash != std::string::npos) line.erase(hash);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.pop_back();
    constexpr const char* k = "last_dir=";
    if (line.rfind(k, 0) == 0) return fs::path(line.substr(9));
  }
  return {};
}

void VrMenu::set_preferred_hz(int hz) {
  preferred_hz_ = (hz <= 0) ? 0 : hz;
  bump();
}

void VrMenu::set_display_hz(float hz) {
  if (std::fabs(display_hz_ - hz) < 0.05f && !info_display_hz_.empty()) {
    display_hz_ = hz;
    return;
  }
  display_hz_ = hz;
  if (hz > 0.5f) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.0f", hz);
    info_display_hz_ = buf;
  } else {
    info_display_hz_ = "-";
  }
  bump();
}

void VrMenu::set_format(ProjectionMode proj, StereoLayout stereo, bool stereo_full) {
  projection_ = proj;
  stereo_ = stereo;
  stereo_full_ = stereo_full;
  bump();
}

void VrMenu::set_audio_tracks(std::vector<AudioTrackRow> tracks, int current_index) {
  audio_tracks_ = std::move(tracks);
  if (audio_tracks_.empty()) {
    audio_track_index_ = 0;
  } else {
    audio_track_index_ = std::clamp(current_index, 0, static_cast<int>(audio_tracks_.size()) - 1);
  }
  bump();
}

void VrMenu::set_audio_track_index(int index) {
  if (audio_tracks_.empty()) {
    audio_track_index_ = 0;
  } else {
    audio_track_index_ = std::clamp(index, 0, static_cast<int>(audio_tracks_.size()) - 1);
  }
  bump();
}

int VrMenu::format_option_count() const { return format_menu_count(projection_); }

void VrMenu::apply_format_index(int index) {
  switch (format_menu_at(projection_, index)) {
    case FormatChoice::Flat: projection_ = ProjectionMode::Flat; break;
    case FormatChoice::Deg180: projection_ = ProjectionMode::Deg180; break;
    case FormatChoice::Deg360: projection_ = ProjectionMode::Deg360; break;
    case FormatChoice::Mono: stereo_ = StereoLayout::Mono; break;
    case FormatChoice::Sbs: stereo_ = StereoLayout::Sbs; break;
    case FormatChoice::Ou: stereo_ = StereoLayout::OverUnder; break;
    case FormatChoice::Full: stereo_full_ = true; break;
    case FormatChoice::Half: stereo_full_ = false; break;
  }
}

void VrMenu::set_preview(std::vector<std::vector<uint8_t>> frames, int w, int h) {
  auto buf = std::make_shared<const std::vector<std::vector<uint8_t>>>(std::move(frames));
  preview_frames_ = std::move(buf);
  preview_w_ = w;
  preview_h_ = h;
  ++gen_;
}

void VrMenu::clear_preview() {
  preview_frames_.reset();
  preview_w_ = preview_h_ = 0;
  ++gen_;
}

void VrMenu::list_directory(const fs::path& dir, bool add_up, const fs::path& up_path,
                            bool up_is_special) {
  entries_.clear();
  if (add_up) {
    Entry up;
    up.name = "..";
    up.path = up_path;
    up.is_dir = true;
    up.is_special = up_is_special;
    entries_.push_back(std::move(up));
  }

  std::error_code ec;
  std::vector<Entry> dirs;
  std::vector<Entry> files;
  for (const auto& it : fs::directory_iterator(dir, ec)) {
    Entry e;
    e.path = it.path();
    e.name = it.path().filename().string();
    if (!e.name.empty() && e.name[0] == '.') continue;
    if (it.is_directory(ec)) {
      e.is_dir = true;
      dirs.push_back(std::move(e));
    } else if (it.is_regular_file(ec) && is_video_ext(it.path())) {
      e.is_video = true;
      files.push_back(std::move(e));
    }
  }
  auto by_name = [](const Entry& a, const Entry& b) { return a.name < b.name; };
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  entries_.insert(entries_.end(), dirs.begin(), dirs.end());
  entries_.insert(entries_.end(), files.begin(), files.end());
}

VrMenu::~VrMenu() {
  if (dlna_mail_) dlna_mail_->job_id.fetch_add(1, std::memory_order_acq_rel);
  dlna_loading_.store(false, std::memory_order_release);
  if (dlna_thread_.joinable()) dlna_thread_.join();
}

void VrMenu::cancel_dlna_job() {
  if (dlna_mail_) dlna_mail_->job_id.fetch_add(1, std::memory_order_acq_rel);
  dlna_loading_.store(false, std::memory_order_release);
  // Detach so the XR thread never blocks on SSDP/Browse (up to several seconds).
  if (dlna_thread_.joinable()) dlna_thread_.detach();
  if (dlna_mail_) {
    std::lock_guard<std::mutex> lock(dlna_mail_->mu);
    dlna_mail_->result = {};
  }
}

void VrMenu::apply_dlna_server_list(const std::string& select_name) {
  entries_.clear();
  Entry up;
  up.name = "..";
  up.is_dir = true;
  up.is_special = true;
  entries_.push_back(std::move(up));
  if (dlna_servers_.empty()) {
    Entry none;
    none.name = "(サーバーなし)";
    none.is_special = true;
    entries_.push_back(std::move(none));
  } else {
    for (size_t i = 0; i < dlna_servers_.size(); ++i) {
      Entry e;
      e.name = dlna_servers_[i].friendly_name;
      e.is_dir = true;
      e.dlna_id = std::to_string(i);
      entries_.push_back(std::move(e));
    }
  }
  select_entry_named(select_name);
  sync_list_pose();
  bump();
}

void VrMenu::apply_dlna_browse_list(const std::vector<dlna::Item>& items, const std::string& select_name) {
  entries_.clear();
  dlna_folder_urls_.clear();
  Entry up;
  up.name = "..";
  up.is_dir = true;
  up.is_special = true;
  entries_.push_back(std::move(up));
  if (items.empty()) {
    Entry empty;
    empty.name = "(空)";
    empty.is_special = true;
    entries_.push_back(std::move(empty));
  } else {
    for (const auto& it : items) {
      Entry e;
      e.name = it.title;
      e.dlna_id = it.id;
      if (it.is_container) {
        e.is_dir = true;
      } else if (it.playable && !it.url.empty()) {
        e.is_video = true;
        e.url = it.url;
        dlna_folder_urls_.push_back(it.url);
      } else {
        e.is_special = true;
        if (it.dtcp_protected && e.name.find("DTCP") == std::string::npos) {
          e.name += " [DTCP・再生不可]";
        } else if (!it.dtcp_protected && e.name.find("再生不可") == std::string::npos) {
          e.name += " [再生不可]";
        }
      }
      entries_.push_back(std::move(e));
    }
  }
  select_entry_named(select_name);
  sync_list_pose();
  bump();
}

void VrMenu::list_dlna_servers() {
  cancel_dlna_job();
  entries_.clear();
  Entry up;
  up.name = "..";
  up.is_dir = true;
  up.is_special = true;
  entries_.push_back(std::move(up));
  cursor_ = 0;
  scroll_ = 0;
  sync_list_pose();

  const uint64_t job = dlna_mail_->job_id.fetch_add(1, std::memory_order_acq_rel) + 1;
  const std::string select = dlna_pending_select_;
  dlna_loading_.store(true, std::memory_order_release);
  dlna_spin_phase_ = 0.f;
  bump();

  auto mail = dlna_mail_;
  dlna_thread_ = std::thread([mail, job, select] {
    auto servers = dlna::discover(2500);
    if (mail->job_id.load(std::memory_order_acquire) != job) return;
    std::lock_guard<std::mutex> lock(mail->mu);
    if (mail->job_id.load(std::memory_order_acquire) != job) return;
    mail->result.job_id = job;
    mail->result.ready = true;
    mail->result.is_discover = true;
    mail->result.servers = std::move(servers);
    mail->result.items.clear();
    mail->result.select_name = select;
  });
}

void VrMenu::list_dlna_browse() {
  cancel_dlna_job();
  entries_.clear();
  dlna_folder_urls_.clear();
  Entry up;
  up.name = "..";
  up.is_dir = true;
  up.is_special = true;
  entries_.push_back(std::move(up));
  cursor_ = 0;
  scroll_ = 0;
  sync_list_pose();

  if (dlna_server_index_ < 0 || dlna_server_index_ >= static_cast<int>(dlna_servers_.size())) {
    Entry err;
    err.name = "(サーバー無効)";
    err.is_special = true;
    entries_.push_back(std::move(err));
    return;
  }

  const dlna::Server srv = dlna_servers_[static_cast<size_t>(dlna_server_index_)];
  const std::string oid = dlna_object_id_;
  const uint64_t job = dlna_mail_->job_id.fetch_add(1, std::memory_order_acq_rel) + 1;
  const std::string select = dlna_pending_select_;
  dlna_loading_.store(true, std::memory_order_release);
  dlna_spin_phase_ = 0.f;
  bump();

  auto mail = dlna_mail_;
  dlna_thread_ = std::thread([mail, job, srv, oid, select] {
    auto items = dlna::browse(srv, oid, 8000);
    if (mail->job_id.load(std::memory_order_acquire) != job) return;
    std::lock_guard<std::mutex> lock(mail->mu);
    if (mail->job_id.load(std::memory_order_acquire) != job) return;
    mail->result.job_id = job;
    mail->result.ready = true;
    mail->result.is_discover = false;
    mail->result.servers.clear();
    mail->result.items = std::move(items);
    mail->result.select_name = select;
  });
}

void VrMenu::poll_dlna_job() {
  if (!dlna_mail_) return;
  DlnaResult done;
  {
    std::lock_guard<std::mutex> lock(dlna_mail_->mu);
    if (!dlna_mail_->result.ready) return;
    if (dlna_mail_->result.job_id != dlna_mail_->job_id.load(std::memory_order_acquire)) {
      dlna_mail_->result = {};
      return;
    }
    done = std::move(dlna_mail_->result);
    dlna_mail_->result = {};
  }
  if (dlna_thread_.joinable()) dlna_thread_.join();
  dlna_loading_.store(false, std::memory_order_release);
  if (done.is_discover) {
    dlna_servers_ = std::move(done.servers);
    apply_dlna_server_list(done.select_name);
  } else {
    apply_dlna_browse_list(done.items, done.select_name);
  }
}

void VrMenu::list_removable_mounts() {
  entries_.clear();
  Entry up;
  up.name = "..";
  up.path.clear();
  up.is_dir = true;
  up.is_special = true;
  entries_.push_back(std::move(up));

  const std::string user = [&]() -> std::string {
    if (passwd* pw = getpwuid(getuid())) {
      if (pw->pw_name) return pw->pw_name;
    }
    if (const char* u = std::getenv("USER"); u && *u) return u;
    return {};
  }();

  std::vector<fs::path> roots;
  if (!user.empty()) {
    roots.push_back(fs::path("/media") / user);
    roots.push_back(fs::path("/run/media") / user);
  }
  roots.push_back("/media");
  roots.push_back("/mnt");

  std::error_code ec;
  std::vector<Entry> mounts;
  for (const auto& root : roots) {
    if (!fs::is_directory(root, ec)) continue;
    for (const auto& it : fs::directory_iterator(root, ec)) {
      if (!it.is_directory(ec)) continue;
      // Skip the user folder itself when scanning /media
      if ((root == "/media" || root == "/run/media") && !user.empty() &&
          it.path().filename() == user) {
        continue;
      }
      Entry e;
      e.path = it.path();
      e.name = it.path().filename().string();
      e.is_dir = true;
      mounts.push_back(std::move(e));
    }
  }
  std::sort(mounts.begin(), mounts.end(),
            [](const Entry& a, const Entry& b) { return a.name < b.name; });
  // Deduplicate by path
  std::vector<Entry> unique;
  for (auto& m : mounts) {
    bool dup = false;
    for (const auto& u : unique) {
      if (u.path == m.path) {
        dup = true;
        break;
      }
    }
    if (!dup) unique.push_back(std::move(m));
  }
  entries_.insert(entries_.end(), unique.begin(), unique.end());
}

void VrMenu::sync_list_pose() {
  focus_f_ = static_cast<float>(cursor_);
  scroll_f_ = static_cast<float>(scroll_);
  list_target_ = cursor_;
  list_gliding_ = false;
}

void VrMenu::step_list_row(int dir) {
  if (entries_.empty() || dir == 0) return;
  const int n = static_cast<int>(entries_.size());
  if (!list_gliding_) list_target_ = std::clamp(static_cast<int>(std::lround(focus_f_)), 0, n - 1);
  const int next = std::clamp(list_target_ + dir, 0, n - 1);
  if (next == list_target_ && std::fabs(focus_f_ - static_cast<float>(list_target_)) < 0.001f) return;
  list_target_ = next;
  list_gliding_ = true;
}

void VrMenu::advance_list_glide(float dt) {
  if (!list_gliding_ || entries_.empty()) return;
  const float step = std::min(dt, 0.05f) / std::max(list_row_secs_, 0.001f);
  const float target = static_cast<float>(list_target_);
  if (std::fabs(focus_f_ - target) <= step) {
    focus_f_ = target;
    list_gliding_ = false;
  } else {
    focus_f_ += std::copysign(step, target - focus_f_);
  }
  clamp_list_window();
  bump();
}

void VrMenu::advance_seek_glide(float /*dt*/) {
  const int dir = stick_seek_repeat_.dir;
  const double elapsed = seek_frame_dt_;
  seek_frame_dt_ = 0;
  // Rate is video seconds per host second. A late paint must not drop this interval.
  if (!(elapsed > 0.0) || !seek_gliding_ || dir == 0) return;
  const double limit = duration_sec_ > 0 ? duration_sec_ : 1.0e9;
  const double next =
      std::clamp(seek_bar_sec_ + seek_step_sec_ * elapsed * static_cast<double>(dir), 0.0, limit);
  if (std::fabs(next - seek_bar_sec_) < 1.0e-6) return;
  seek_bar_sec_ = next;
  seek_target_sec_ = next;
  seek_bar_hold_ = true;
  bump();
}

void VrMenu::set_seek_frame_dt(float dt) { seek_frame_dt_ = dt > 0.f ? static_cast<double>(dt) : 0.0; }

void VrMenu::note_seek_bar_drawn(double sec) {
  seek_drawn_sec_ = sec;
  seek_bar_drawn_ = true;
}

void VrMenu::clear_seek_bar_drawn() { seek_bar_drawn_ = false; }

uint64_t VrMenu::publish_seek_bar() {
  if (std::fabs(seek_bar_sec_ - seek_published_sec_) < 0.0005) return 0;
  seek_published_sec_ = seek_bar_sec_;
  bump();
  return gen_;
}

void VrMenu::clamp_list_window() {
  const int n = static_cast<int>(entries_.size());
  if (n <= 0) {
    focus_f_ = 0.f;
    scroll_f_ = 0.f;
    cursor_ = 0;
    scroll_ = 0;
    return;
  }
  focus_f_ = std::clamp(focus_f_, 0.f, static_cast<float>(n - 1));
  cursor_ = std::clamp(static_cast<int>(std::lround(focus_f_)), 0, n - 1);
  const float max_scroll = static_cast<float>(std::max(0, n - kVisibleRows));
  if (focus_f_ < scroll_f_) scroll_f_ = focus_f_;
  if (focus_f_ > scroll_f_ + static_cast<float>(kVisibleRows - 1)) {
    scroll_f_ = focus_f_ - static_cast<float>(kVisibleRows - 1);
  }
  scroll_f_ = std::clamp(scroll_f_, 0.f, max_scroll);
  scroll_ = std::clamp(static_cast<int>(std::floor(scroll_f_ + 1e-4f)), 0, static_cast<int>(max_scroll));
}

void VrMenu::refresh_dir(const std::string& select_name) {
  cursor_ = 0;
  scroll_ = 0;
  sync_list_pose();
  entries_.clear();

  if (place_ == Place::Roots) {
    Entry home;
    home.name = "[ホーム]";
    home.path = home_;
    home.is_dir = true;
    home.is_special = true;
    entries_.push_back(std::move(home));

    Entry rem;
    rem.name = "[リムーバブル]";
    rem.path.clear();
    rem.is_dir = true;
    rem.is_special = true;
    entries_.push_back(std::move(rem));

    Entry net;
    net.name = "[ネットワーク]";
    net.path.clear();
    net.is_dir = true;
    net.is_special = true;
    entries_.push_back(std::move(net));

    for (const LiveApp& app : live_apps_) {
      if (app.name.empty() || app.url.empty()) continue;
      Entry la;
      la.name = "[" + app.name + "]";
      la.url = app.url;
      la.path.clear();
      la.is_special = true;
      entries_.push_back(std::move(la));
    }

    Entry apps;
    apps.name = "[アプリ]";
    apps.path.clear();
    apps.is_dir = true;
    apps.is_special = true;
    entries_.push_back(std::move(apps));

    select_entry_named(select_name);
    return;
  }

  if (place_ == Place::AppsList) {
    Entry up;
    up.name = "..";
    up.is_dir = true;
    up.is_special = true;
    entries_.push_back(std::move(up));
    for (size_t i = 0; i < desktop_apps_.size(); ++i) {
      const DesktopApp& app = desktop_apps_[i];
      if (app.name.empty() || app.exec.empty()) continue;
      Entry e;
      e.name = app.name;
      e.exec = app.exec;
      e.exec_args = app.args;
      e.desktop_app_index = static_cast<int>(i);
      e.is_dir = !app.titles.empty();
      e.is_special = true;
      entries_.push_back(std::move(e));
    }
    select_entry_named(select_name);
    return;
  }

  if (place_ == Place::AppTitles) {
    Entry up;
    up.name = "..";
    up.is_dir = true;
    up.is_special = true;
    entries_.push_back(std::move(up));
    if (desktop_app_focus_ >= 0 && desktop_app_focus_ < static_cast<int>(desktop_apps_.size())) {
      const DesktopApp& app = desktop_apps_[static_cast<size_t>(desktop_app_focus_)];
      for (const DesktopTitle& t : app.titles) {
        if (t.name.empty()) continue;
        Entry e;
        e.name = t.name;
        e.exec = app.exec;
        e.exec_args = t.args.empty() ? app.args : t.args;
        e.monitor_span = t.monitor_span > 0 ? t.monitor_span : 1;
        e.desktop_app_index = desktop_app_focus_;
        e.is_special = true;
        entries_.push_back(std::move(e));
      }
    }
    select_entry_named(select_name);
    return;
  }

  if (place_ == Place::NetworkHub) {
    Entry up;
    up.name = "..";
    up.is_dir = true;
    up.is_special = true;
    entries_.push_back(std::move(up));
    Entry dlna;
    dlna.name = "DLNA";
    dlna.is_dir = true;
    dlna.is_special = true;
    entries_.push_back(std::move(dlna));
    Entry smb;
    smb.name = "smb（todo）";
    smb.is_special = true;
    entries_.push_back(std::move(smb));
    select_entry_named(select_name);
    return;
  }

  if (place_ == Place::NetworkList) {
    dlna_pending_select_ = select_name;
    list_dlna_servers();
    return;
  }

  if (place_ == Place::NetworkTree) {
    dlna_pending_select_ = select_name;
    list_dlna_browse();
    return;
  }

  if (place_ == Place::RemovableList) {
    list_removable_mounts();
    select_entry_named(select_name);
    return;
  }

  if (place_ == Place::HomeTree) {
    const bool at_home = (cwd_ == home_);
    list_directory(cwd_, true, at_home ? fs::path{} : cwd_.parent_path(), at_home);
    select_entry_named(select_name);
    return;
  }

  if (place_ == Place::RemovableTree) {
    const bool at_mount = (cwd_ == removable_root_);
    list_directory(cwd_, true, at_mount ? fs::path{} : cwd_.parent_path(), at_mount);
    select_entry_named(select_name);
  }
}

void VrMenu::select_entry_named(const std::string& name) {
  if (name.empty() || entries_.empty()) return;
  for (int i = 0; i < static_cast<int>(entries_.size()); ++i) {
    if (entries_[static_cast<size_t>(i)].name == name) {
      cursor_ = i;
      if (cursor_ < scroll_) scroll_ = cursor_;
      if (cursor_ >= scroll_ + kVisibleRows) scroll_ = cursor_ - kVisibleRows + 1;
      sync_list_pose();
      return;
    }
  }
}

void VrMenu::close_controls_edit() {
  controls_edit_ = ControlsEdit::None;
  picker_cursor_ = 0;
}

void VrMenu::move_cursor(int delta) {
  if (screen_ == Screen::Format) {
    const int n = format_option_count();
    format_cursor_ = (format_cursor_ + delta + n) % n;
    bump();
    return;
  }
  if (controls_visible_ && controls_edit_ == ControlsEdit::None && screen_ == Screen::Player) {
    transport_cursor_ = (transport_cursor_ + delta + kTransportCount) % kTransportCount;
    bump();
    return;
  }
  if (entries_.empty()) return;
  cursor_ = std::clamp(cursor_ + delta, 0, static_cast<int>(entries_.size()) - 1);
  if (cursor_ < scroll_) scroll_ = cursor_;
  if (cursor_ >= scroll_ + kVisibleRows) scroll_ = cursor_ - kVisibleRows + 1;
  sync_list_pose();
  bump();
}

void VrMenu::page_cursor(int dir) {
  if ((screen_ != Screen::Browser && screen_ != Screen::AppMenu) || entries_.empty() || dir == 0) return;
  const int n = static_cast<int>(entries_.size());
  const int page = std::max(1, kVisibleRows);
  const int max_scroll = std::max(0, n - page);
  cursor_ = std::clamp(cursor_ + dir * page, 0, n - 1);
  scroll_ = std::clamp(scroll_ + dir * page, 0, max_scroll);
  if (cursor_ < scroll_) cursor_ = scroll_;
  if (cursor_ >= scroll_ + page) cursor_ = std::min(n - 1, scroll_ + page - 1);
  sync_list_pose();
  bump();
}

std::string VrMenu::sibling_video(int delta) const {
  if (media_path_.empty() || delta == 0) return {};
  const std::string cur_s = media_path_.string();
  if (cur_s.rfind("http://", 0) == 0 || cur_s.rfind("https://", 0) == 0) {
    if (dlna_folder_urls_.empty()) return {};
    int idx = -1;
    for (int i = 0; i < static_cast<int>(dlna_folder_urls_.size()); ++i) {
      if (dlna_folder_urls_[static_cast<size_t>(i)] == cur_s) {
        idx = i;
        break;
      }
    }
    if (idx < 0) return {};
    const int ni = idx + delta;
    if (ni < 0 || ni >= static_cast<int>(dlna_folder_urls_.size())) return {};
    return dlna_folder_urls_[static_cast<size_t>(ni)];
  }
  const fs::path dir = media_path_.parent_path();
  if (dir.empty()) return {};

  std::error_code ec;
  std::vector<fs::path> vids;
  for (const auto& it : fs::directory_iterator(dir, ec)) {
    if (!it.is_regular_file(ec)) continue;
    if (!is_video_ext(it.path())) continue;
    vids.push_back(it.path());
  }
  std::sort(vids.begin(), vids.end(), [](const fs::path& a, const fs::path& b) {
    return a.filename().string() < b.filename().string();
  });
  if (vids.empty()) return {};

  std::error_code cec;
  const fs::path cur = fs::weakly_canonical(media_path_, cec);
  int idx = -1;
  for (int i = 0; i < static_cast<int>(vids.size()); ++i) {
    const fs::path c = fs::weakly_canonical(vids[static_cast<size_t>(i)], cec);
    if (c == cur || vids[static_cast<size_t>(i)] == media_path_) {
      idx = i;
      break;
    }
  }
  if (idx < 0) {
    const std::string name = media_path_.filename().string();
    for (int i = 0; i < static_cast<int>(vids.size()); ++i) {
      if (vids[static_cast<size_t>(i)].filename().string() == name) {
        idx = i;
        break;
      }
    }
  }
  if (idx < 0) return {};
  const int ni = idx + delta;
  if (ni < 0 || ni >= static_cast<int>(vids.size())) return {};
  return vids[static_cast<size_t>(ni)].string();
}

float VrMenu::step_rate(float cur, int dir) const {
  static constexpr float kSteps[] = {0.5f, 0.75f, 1.f,  1.25f, 1.5f, 2.f,  2.5f, 3.f,
                                     4.f,  5.f,   6.f,  8.f,   10.f, 12.f, 15.f, 20.f};
  constexpr int n = static_cast<int>(sizeof(kSteps) / sizeof(kSteps[0]));
  int idx = 0;
  float best = std::fabs(kSteps[0] - cur);
  for (int i = 1; i < n; ++i) {
    const float d = std::fabs(kSteps[i] - cur);
    if (d < best) {
      best = d;
      idx = i;
    }
  }
  idx = std::clamp(idx + dir, 0, n - 1);
  return kSteps[idx];
}

float VrMenu::step_playback_rate(float cur, int dir) const {
  static constexpr float kSteps[] = {0.5f, 0.75f, 1.f, 1.25f, 1.5f, 1.75f, 2.f};
  constexpr int n = static_cast<int>(sizeof(kSteps) / sizeof(kSteps[0]));
  int idx = 0;
  float best = std::fabs(kSteps[0] - cur);
  for (int i = 1; i < n; ++i) {
    const float d = std::fabs(kSteps[i] - cur);
    if (d < best) {
      best = d;
      idx = i;
    }
  }
  idx = std::clamp(idx + dir, 0, n - 1);
  return kSteps[idx];
}

fs::path VrMenu::user_conf_path() const {
  return home_ / ".config" / "monasphere" / "monasphere.conf";
}

void VrMenu::load_volume() {
  volume_ = 0.2f;
  std::ifstream in(user_conf_path());
  if (!in) return;
  std::string line;
  while (std::getline(in, line)) {
    const auto hash = line.find('#');
    if (hash != std::string::npos) line.erase(hash);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.pop_back();
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i > 0) line.erase(0, i);
    if (line.rfind("volume=", 0) == 0) {
      try {
        volume_ = std::stof(line.substr(7));
      } catch (...) {
      }
    }
  }
  volume_cap_ = 1.f;
  volume_ = std::clamp(volume_, 0.f, volume_cap_);
}

void VrMenu::save_volume() const {
  const fs::path conf = user_conf_path();
  std::error_code ec;
  fs::create_directories(conf.parent_path(), ec);
  std::vector<std::string> kept;
  {
    std::ifstream in(conf);
    std::string line;
    while (std::getline(in, line)) {
      if (line.rfind("volume=", 0) == 0 || line.empty()) continue;
      kept.push_back(line);
    }
  }
  std::ofstream out(conf, std::ios::trunc);
  if (!out) return;
  for (const std::string& line : kept) out << line << '\n';
  out << "volume=" << volume_ << '\n';
}

void VrMenu::activate() {
  if (screen_ == Screen::Format) {
    apply_format_index(format_cursor_);
    bump();
    return;
  }
  if (screen_ == Screen::Player) {
    // Handled in update()
    return;
  }
  if (entries_.empty() || cursor_ < 0 || cursor_ >= static_cast<int>(entries_.size())) return;
  if (network_busy()) {
    if (entries_[static_cast<size_t>(cursor_)].name == "..") go_back();
    return;
  }
  const Entry& e = entries_[static_cast<size_t>(cursor_)];

  if (place_ == Place::Roots) {
    if (e.name == "[ホーム]") {
      place_ = Place::HomeTree;
      // Prefer last remembered home path from init(); fall back to $HOME.
      if (cwd_.empty() || (!path_under(cwd_, home_) && cwd_ != home_)) cwd_ = home_;
      refresh_dir();
      save_last_dir();
      bump();
      return;
    }
    if (e.name == "[リムーバブル]") {
      place_ = Place::RemovableList;
      refresh_dir();
      bump();
      return;
    }
    if (e.name == "[ネットワーク]") {
      place_ = Place::NetworkHub;
      refresh_dir();
      bump();
      return;
    }
    if (e.name == "[アプリ]") {
      place_ = Place::AppsList;
      refresh_dir();
      bump();
      return;
    }
  }

  if (place_ == Place::AppsList) {
    if (e.name == ".." || (e.is_special && e.name == "..")) {
      go_back();
      return;
    }
    if (e.is_dir && e.desktop_app_index >= 0) {
      desktop_app_focus_ = e.desktop_app_index;
      place_ = Place::AppTitles;
      refresh_dir();
      bump();
      return;
    }
    // Desktop app open is handled in update() via open_desktop_app.
    return;
  }

  if (place_ == Place::AppTitles) {
    if (e.name == ".." || (e.is_special && e.name == "..")) {
      go_back();
      return;
    }
    // Title open is handled in update() via open_desktop_app.
    return;
  }

  if (place_ == Place::NetworkHub) {
    if (e.name == ".." || (e.is_special && e.name == "..")) {
      go_back();
      return;
    }
    if (e.name == "DLNA") {
      place_ = Place::NetworkList;
      refresh_dir();
      bump();
      return;
    }
    if (e.name == "smb（todo）") {
      // Placeholder until SMB browsing is implemented.
      bump();
      return;
    }
  }

  if (place_ == Place::NetworkList) {
    if (e.name == "..") {
      place_ = Place::NetworkHub;
      refresh_dir("DLNA");
      bump();
      return;
    }
    if (e.is_dir && !e.dlna_id.empty()) {
      dlna_server_index_ = std::atoi(e.dlna_id.c_str());
      dlna_object_id_ = "0";
      dlna_id_stack_.clear();
      place_ = Place::NetworkTree;
      refresh_dir();
      bump();
      return;
    }
  }

  if (place_ == Place::NetworkTree) {
    if (e.name == ".." || (e.is_special && e.name == "..")) {
      go_back();
      return;
    }
    if (e.is_dir && !e.dlna_id.empty()) {
      dlna_id_stack_.push_back(dlna_object_id_);
      dlna_object_id_ = e.dlna_id;
      refresh_dir();
      bump();
      return;
    }
    if (e.is_video) {
      return;  // open handled by update()
    }
  }

  if (place_ == Place::RemovableList) {
    if (e.name == ".." || e.is_special) {
      place_ = Place::Roots;
      refresh_dir();
      bump();
      return;
    }
    if (e.is_dir) {
      place_ = Place::RemovableTree;
      removable_root_ = e.path;
      cwd_ = e.path;
      refresh_dir();
      save_last_dir();
      bump();
      return;
    }
  }

  if (e.name == ".." || (e.is_special && e.name == "..")) {
    go_back();
    return;
  }

  if (e.is_dir) {
    if (place_ == Place::HomeTree) {
      if (!path_under(e.path, home_) && e.path != home_) return;
      cwd_ = e.path;
      refresh_dir();
      save_last_dir();
      bump();
      return;
    }
    if (place_ == Place::RemovableTree) {
      if (!path_under(e.path, removable_root_) && e.path != removable_root_) return;
      cwd_ = e.path;
      refresh_dir();
      save_last_dir();
      bump();
      return;
    }
  }

  if (e.is_video) {
    // Open handled by update output
  }
}

void VrMenu::show_file_browser() {
  visible_ = true;
  controls_visible_ = false;
  close_controls_edit();
  clear_desktop_app_live();
  screen_ = Screen::Browser;
  place_ = Place::Roots;
  refresh_dir({});
  bump();
}

void VrMenu::show_apps_list() {
  visible_ = true;
  controls_visible_ = false;
  close_controls_edit();
  clear_desktop_app_live();
  screen_ = Screen::Browser;
  desktop_app_focus_ = -1;
  place_ = Place::AppsList;
  refresh_dir({});
  bump();
}

void VrMenu::show_app_return_place() {
  visible_ = true;
  controls_visible_ = false;
  close_controls_edit();
  clear_desktop_app_live();
  screen_ = Screen::Browser;
  Place want = app_return_place_;
  int focus = app_return_focus_;
  if (want == Place::AppTitles) {
    if (focus < 0 || focus >= static_cast<int>(desktop_apps_.size())) {
      want = Place::AppsList;
      focus = -1;
    }
  } else if (want != Place::AppsList) {
    want = Place::AppsList;
    focus = -1;
  }
  place_ = want;
  desktop_app_focus_ = focus;
  if (place_ == Place::AppTitles) {
    refresh_dir({});
  } else {
    refresh_dir({});
  }
  bump();
}

void VrMenu::set_flat_seat_index(int index) {
  if (index < -1 || index >= kFlatScalePresetCount) return;
  if (flat_seat_index_ == index) return;
  flat_seat_index_ = index;
  if (visible_ && screen_ == Screen::AppMenu) {
    const int keep = cursor_;
    rebuild_app_menu();
    cursor_ = std::clamp(keep, 0, std::max(0, static_cast<int>(entries_.size()) - 1));
    sync_list_pose();
    bump();
  }
}

void VrMenu::clear_desktop_app_live() {
  desktop_app_live_ = false;
  if (screen_ == Screen::AppMenu) screen_ = Screen::Browser;
}

void VrMenu::rebuild_app_menu() {
  entries_.clear();
  const int idx = (flat_seat_index_ >= 0 && flat_seat_index_ < kFlatScalePresetCount) ? flat_seat_index_ : 0;
  Entry dist;
  // Screen distance presets (Near / Cinema / Far) — not seat wording.
  dist.name = std::string("スクリーン距離  ") + kFlatScalePresets[idx].name;
  dist.is_special = true;
  entries_.push_back(std::move(dist));
  Entry leave;
  leave.name = "終了";
  leave.is_special = true;
  entries_.push_back(std::move(leave));
  cursor_ = std::clamp(cursor_, 0, static_cast<int>(entries_.size()) - 1);
  scroll_ = 0;
  sync_list_pose();
}

void VrMenu::go_back() {
  if (screen_ == Screen::Format) {
    screen_ = Screen::Browser;
    bump();
    return;
  }
  if (screen_ == Screen::Player) {
    controls_visible_ = false;
    bump();
    return;
  }

  if (network_busy()) {
    cancel_dlna_job();
    // Fall through to leave the loading place.
  }

  if (place_ == Place::Roots) {
    visible_ = false;
    bump();
    return;
  }

  if (place_ == Place::RemovableList) {
    place_ = Place::Roots;
    refresh_dir("[リムーバブル]");
    bump();
    return;
  }

  if (place_ == Place::NetworkHub) {
    place_ = Place::Roots;
    refresh_dir("[ネットワーク]");
    bump();
    return;
  }

  if (place_ == Place::AppTitles) {
    std::string focus_name;
    if (desktop_app_focus_ >= 0 && desktop_app_focus_ < static_cast<int>(desktop_apps_.size())) {
      focus_name = desktop_apps_[static_cast<size_t>(desktop_app_focus_)].name;
    }
    desktop_app_focus_ = -1;
    place_ = Place::AppsList;
    refresh_dir(focus_name);
    bump();
    return;
  }

  if (place_ == Place::AppsList) {
    desktop_app_focus_ = -1;
    place_ = Place::Roots;
    refresh_dir("[アプリ]");
    bump();
    return;
  }

  if (place_ == Place::NetworkList) {
    place_ = Place::NetworkHub;
    refresh_dir("DLNA");
    bump();
    return;
  }

  if (place_ == Place::NetworkTree) {
    if (!dlna_id_stack_.empty()) {
      dlna_object_id_ = dlna_id_stack_.back();
      dlna_id_stack_.pop_back();
      refresh_dir();
      bump();
      return;
    }
    const std::string left =
        (dlna_server_index_ >= 0 && dlna_server_index_ < static_cast<int>(dlna_servers_.size()))
            ? dlna_servers_[static_cast<size_t>(dlna_server_index_)].friendly_name
            : std::string{};
    place_ = Place::NetworkList;
    dlna_server_index_ = -1;
    dlna_object_id_ = "0";
    refresh_dir(left);
    bump();
    return;
  }

  if (place_ == Place::HomeTree) {
    if (cwd_ == home_) {
      place_ = Place::Roots;
      refresh_dir("[ホーム]");
      bump();
      return;
    }
    const std::string left = cwd_.filename().string();
    fs::path parent = cwd_.parent_path();
    if (!path_under(parent, home_) && parent != home_) {
      place_ = Place::Roots;
      refresh_dir("[ホーム]");
      bump();
      return;
    }
    cwd_ = parent;
    refresh_dir(left);
    save_last_dir();
    bump();
    return;
  }

  if (place_ == Place::RemovableTree) {
    if (cwd_ == removable_root_) {
      const std::string left = removable_root_.filename().string();
      place_ = Place::RemovableList;
      removable_root_.clear();
      refresh_dir(left);
      bump();
      return;
    }
    const std::string left = cwd_.filename().string();
    fs::path parent = cwd_.parent_path();
    if (!path_under(parent, removable_root_) && parent != removable_root_) {
      const std::string mount = removable_root_.filename().string();
      place_ = Place::RemovableList;
      removable_root_.clear();
      refresh_dir(mount);
      bump();
      return;
    }
    cwd_ = parent;
    refresh_dir(left);
    save_last_dir();
    bump();
  }
}

void VrMenu::bump() { ++gen_; }

void VrMenu::hover_pointer(float u, float v, int tex_w, int tex_h) {
  if (tex_w <= 0 || tex_h <= 0) return;
  const int px = static_cast<int>(std::clamp(u, 0.f, 1.f) * static_cast<float>(tex_w));
  const int py = static_cast<int>(std::clamp(v, 0.f, 1.f) * static_cast<float>(tex_h));
  pointer_px_ = px;
  pointer_py_ = py;
  pointer_tex_w_ = tex_w;
  pointer_tex_h_ = tex_h;

  if (controls_visible_) {
    const bool has_info = !info_video_codec_.empty() || !info_res_.empty() || !info_audio_codec_.empty();
    const int info_h = has_info ? 72 : 0;
    constexpr int kFootH = 40;
    constexpr int kTitleOff = 4;
    constexpr int kTitleH = 24;
    constexpr int kTitleScrubGap = 8;
    const int scrub_off = kTitleOff + kTitleH + kTitleScrubGap;
    const int transport_off = scrub_off + 18;
    const int info_off = transport_off + 45 + 8;
    const int above_foot = has_info ? (info_off + (info_h - 8)) : (transport_off + 45 + 10);
    const int panel_h = above_foot + kFootH;
    const int panel_y = tex_h - panel_h;
    constexpr int kTransportSq = 45;
    constexpr int kBtnGap = 4;
    constexpr int kGroupGap = 6;
    constexpr int kVolW = 118;
    constexpr int kAudioW = 90;
    constexpr int kFmtW = 90;
    const int row_w = kTransportSq * 6 + kBtnGap * 5 + kGroupGap + kTransportSq + kBtnGap + kVolW +
                      kGroupGap + kAudioW + kBtnGap + kFmtW;
    const int panel_w = row_w + 24;
    const int panel_x = std::max(0, (tex_w - panel_w) / 2);
    const int y = panel_y + transport_off;
    int x = panel_x + 12;
    auto hit = [&](int w, int h) { return px >= x && px < x + w && py >= y && py < y + h; };
    for (int i = 0; i < 6; ++i) {
      if (hit(kTransportSq, kTransportSq)) {
        if (transport_cursor_ != i) {
          transport_cursor_ = i;
          bump();
        }
        return;
      }
      x += kTransportSq + kBtnGap;
    }
    x += kGroupGap;
    const int chips[4] = {kMute, kVolume, kAudioTrack, kFormat};
    const int widths[4] = {kTransportSq, kVolW, kAudioW, kFmtW};
    for (int i = 0; i < 4; ++i) {
      if (hit(widths[i], kTransportSq)) {
        if (transport_cursor_ != chips[i]) {
          transport_cursor_ = chips[i];
          bump();
        }
        return;
      }
      x += widths[i] + kBtnGap;
    }
    return;
  }

  if (!visible_) return;
  if (screen_ == Screen::Browser || screen_ == Screen::AppMenu) {
    const int list_top = screen_ == Screen::AppMenu ? ((tex_h - (48 + std::max(1, static_cast<int>(entries_.size())) * 34 + 44)) / 2 + 48) : 64;
    const int row_h = 34;
    if (py < list_top) return;
    const int row = static_cast<int>(scroll_f_) + (py - list_top) / row_h;
    if (row < 0 || row >= static_cast<int>(entries_.size())) return;
    if (cursor_ != row) {
      cursor_ = row;
      sync_list_pose();
      bump();
    }
  } else if (screen_ == Screen::Format) {
    const int row = (py - 80) / 44;
    const int n = format_option_count();
    if (row >= 0 && row < n && format_cursor_ != row) {
      format_cursor_ = row;
      bump();
    }
  }
}

VrMenu::Output VrMenu::tick_seek_bar(bool r2_held, float stick_x, float dt) {
  Output out;
  const bool bar_up = controls_visible_ || seek_bar_only_;
  if (!bar_up || duration_sec_ <= 0 || (controls_visible_ && controls_edit_ != ControlsEdit::None)) {
    if (bar_scrubbing_ && !r2_held) {
      out.seek_commit = true;
      out.seek = true;
      out.seek_sec = bar_scrub_sec_;
      bar_scrubbing_ = false;
      bump();
    } else if (!r2_held) {
      bar_scrubbing_ = false;
    }
    return out;
  }

  const bool has_info = !info_video_codec_.empty() || !info_res_.empty() || !info_audio_codec_.empty();
  const int info_h = has_info ? 72 : 0;
  constexpr int kFootH = 40;
  const int scrub_off = 4 + 24 + 8;
  const int transport_off = scrub_off + 18;
  const int info_off = transport_off + 45 + 8;
  const int above_foot = has_info ? (info_off + (info_h - 8)) : (transport_off + 45 + 10);
  const int panel_h = above_foot + kFootH;
  const int panel_y = pointer_tex_h_ - panel_h;
  const int row_w = 45 * 6 + 4 * 5 + 6 + 45 + 4 + 118 + 6 + 90 + 4 + 90;
  const int panel_w = row_w + 24;
  const int panel_x = std::max(0, (pointer_tex_w_ - panel_w) / 2);
  const int bar_x = panel_x + 12;
  const int bar_w = std::max(40, panel_w - 24 - 168 - 10);
  const int scrub_y = panel_y + scrub_off;
  const bool on_bar = pointer_px_ >= bar_x && pointer_px_ < bar_x + bar_w && pointer_py_ >= scrub_y - 10 &&
                      pointer_py_ < scrub_y + 20;

  auto time_at = [&](int px) {
    const float t = std::clamp(static_cast<float>(px - bar_x) / static_cast<float>(bar_w), 0.f, 1.f);
    return static_cast<double>(t) * duration_sec_;
  };

  if (r2_held && (on_bar || bar_scrubbing_)) {
    if (!bar_scrubbing_) {
      bar_scrubbing_ = true;
      bar_scrub_sec_ = on_bar ? time_at(pointer_px_) : position_sec_;
      out.seek_scrubbing = true;
      out.seek_sec = bar_scrub_sec_;
      seek_bar_sec_ = bar_scrub_sec_;
      seek_bar_hold_ = true;
      bump();
    } else {
      const double before = bar_scrub_sec_;
      if (std::fabs(stick_x) > 0.25f) {
        const double span = std::max(30.0, duration_sec_ * 0.25);
        bar_scrub_sec_ += static_cast<double>(stick_x) * span * static_cast<double>(dt);
      } else if (on_bar) {
        bar_scrub_sec_ = time_at(pointer_px_);
      }
      bar_scrub_sec_ = std::clamp(bar_scrub_sec_, 0.0, duration_sec_);
      seek_bar_sec_ = bar_scrub_sec_;
      out.seek_scrubbing = true;
      out.seek_sec = bar_scrub_sec_;
      if (std::fabs(bar_scrub_sec_ - before) > 0.01) bump();
    }
    return out;
  }

  if (bar_scrubbing_ && !r2_held) {
    out.seek_commit = true;
    out.seek = true;
    out.seek_sec = bar_scrub_sec_;
    bar_scrubbing_ = false;
    bump();
  }
  return out;
}

void VrMenu::set_vr_hints(bool on) {
  if (vr_hints_ == on) return;
  vr_hints_ = on;
  bump();
}

VrMenu::Output VrMenu::playback_button() {
  Output out;
  if (controls_visible_ && controls_edit_ != ControlsEdit::None) {
    if (controls_edit_ == ControlsEdit::Volume && volume_ != pick_volume_) {
      out.volume_delta = pick_volume_ - volume_;
      volume_ = pick_volume_;
      save_volume();
    }
    close_controls_edit();
    bump();
    return out;
  }
  if (visible_) {
    visible_ = false;
  }
  controls_visible_ = !controls_visible_;
  if (controls_visible_) {
    screen_ = Screen::Player;
    close_controls_edit();
  } else {
    close_controls_edit();
  }
  bump();
  return out;
}

bool VrMenu::close_button() {
  if (controls_visible_ && controls_edit_ != ControlsEdit::None) {
    close_controls_edit();
    bump();
    return true;
  }
  if (controls_visible_) {
    controls_visible_ = false;
    close_controls_edit();
    bump();
    return true;
  }
  if (!visible_) return false;
  if (screen_ == Screen::AppMenu) {
    visible_ = false;
    bump();
    return true;
  }
  go_back();
  return true;
}

VrMenu::Output VrMenu::update(const PadInput& in, float dt) {
  Output out;
  poll_dlna_job();
  if (dlna_loading_.load(std::memory_order_acquire)) {
    // ~1.5 rev/s; host paints ~60 Hz while loading so motion stays smooth.
    dlna_spin_phase_ += dt * 9.5f;
    if (dlna_spin_phase_ > 6.2831853f) dlna_spin_phase_ = std::fmod(dlna_spin_phase_, 6.2831853f);
  }
  nav_cooldown_ = std::max(0.f, nav_cooldown_ - dt);

  const bool confirm = in.confirm && !prev_confirm_;
  const bool menu_toggle = in.menu_toggle && !prev_menu_toggle_;
  prev_confirm_ = in.confirm;
  prev_menu_toggle_ = in.menu_toggle;

  // L2 slows, R2 speeds up. Both together reset to ×1, then both must be released.
  {
    const bool l2 = in.l2_held;
    const bool r2 = in.r2_held;
    if (l2 && r2) {
      if (!rate_trigger_lock_ && !visible_) {
        rate_ = 1.f;
        out.rate_changed = true;
        out.rate = 1.f;
        bump();
      }
      rate_trigger_lock_ = true;
      rate_trigger_repeat_ = {};
    } else if (!l2 && !r2) {
      rate_trigger_lock_ = false;
      rate_trigger_repeat_ = {};
    } else if (rate_trigger_lock_ || visible_) {
      rate_trigger_repeat_ = {};
    } else {
      const int dir = r2 ? 1 : -1;
      constexpr float kInitial = 0.40f;
      constexpr float kRepeat = 0.12f;
      auto fire = [&](int d) {
        rate_ = step_playback_rate(rate_, d);
        out.rate_changed = true;
        out.rate = rate_;
        bump();
      };
      if (dir != rate_trigger_repeat_.dir) {
        rate_trigger_repeat_.dir = dir;
        rate_trigger_repeat_.held = 0.f;
        rate_trigger_repeat_.repeating = false;
        fire(dir);
      } else {
        rate_trigger_repeat_.held += dt;
        const float need = rate_trigger_repeat_.repeating ? kRepeat : kInitial;
        if (rate_trigger_repeat_.held >= need) {
          rate_trigger_repeat_.held -= need;
          if (rate_trigger_repeat_.held > kRepeat) rate_trigger_repeat_.held = 0.f;
          rate_trigger_repeat_.repeating = true;
          fire(dir);
        }
      }
    }
  }

  // B / ○: release backs out (level tracking so a held B does not repeat).
  bool back_short = false;
  if (in.back_held) {
    if (!back_held_) back_held_ = true;
  } else if (back_held_) {
    back_short = true;
    back_held_ = false;
  }
  prev_back_ = in.back_held;

  if (menu_toggle) {
    if (visible_) {
      visible_ = false;
    } else {
      visible_ = true;
      controls_visible_ = false;
      close_controls_edit();
      if (desktop_app_live_) {
        screen_ = Screen::AppMenu;
        rebuild_app_menu();
      } else {
        screen_ = Screen::Browser;
      }
    }
    bump();
    return out;
  }

  // B short: back in menus / close edit / toggle playback controls
  if (back_short) {
    if (controls_visible_ && controls_edit_ != ControlsEdit::None) {
      if (controls_edit_ == ControlsEdit::Volume && volume_ != pick_volume_) {
        out.volume_delta = pick_volume_ - volume_;
        volume_ = pick_volume_;
        save_volume();
      }
      close_controls_edit();
      bump();
      return out;
    }
    if (visible_) {
      if (screen_ == Screen::AppMenu) {
        visible_ = false;
        bump();
      } else if (screen_ == Screen::Format) {
        screen_ = Screen::Browser;
        bump();
      } else {
        go_back();
      }
    } else {
      controls_visible_ = !controls_visible_;
      if (controls_visible_) {
        screen_ = Screen::Player;
        close_controls_edit();
      } else {
        close_controls_edit();
      }
      bump();
    }
    return out;
  }

  // Left stick and LB/RB share this path. The stick picks the step; LB/RB are 30s per host second.
  auto seek_gesture = [&]() {
    const bool was_gliding = seek_gliding_;
    if (media_path_.empty()) {
      stick_seek_repeat_ = {};
      seek_max_band_hold_sec_ = 0.f;
      if (seek_gliding_) {
        seek_bar_sec_ = seek_target_sec_;
        seek_gliding_ = false;
      }
      seek_glide_paint_ = was_gliding;
      return;
    }
    constexpr float kDead = 0.20f;
    // Video seconds per host second. At 60 UI fps, 60 is +1s per update, 480 is +8s.
    constexpr double kRates[] = {15, 30, 60, 120, 240, 480};
    constexpr double kButtonRate = 30;
    int dir = 0;
    int band = -1;
    const float mag = std::fabs(in.stick_x);
    if (mag > kDead) {
      const float t = std::clamp((mag - kDead) / (1.f - kDead), 0.f, 1.f);
      band = std::min(5, static_cast<int>(t * 6.f));
      seek_step_sec_ = kRates[band];
      dir = in.stick_x > 0.f ? 1 : -1;
      // Band 6 (index 5): hold 1s→×2, 2s→×3, 3s→×4. Leave band → reset timer.
      if (band == 5) {
        seek_max_band_hold_sec_ += dt > 0.f ? dt : 0.f;
        const double mul = seek_max_band_hold_sec_ >= 3.f   ? 4.0
                           : seek_max_band_hold_sec_ >= 2.f ? 3.0
                           : seek_max_band_hold_sec_ >= 1.f ? 2.0
                                                           : 1.0;
        seek_step_sec_ = kRates[5] * mul;
      } else {
        seek_max_band_hold_sec_ = 0.f;
      }
    } else {
      seek_max_band_hold_sec_ = 0.f;
      bool back = in.seek_back_held;
      bool fwd = in.seek_forward_held;
      if (controls_visible_ && controls_edit_ == ControlsEdit::None) {
        const bool stick_up = in.nav_up || in.stick_y > 0.55f;
        const bool stick_down = in.nav_down || in.stick_y < -0.55f;
        if (stick_up == stick_down && in.confirm_held) {
          if (transport_cursor_ == kSeekBack) back = true;
          if (transport_cursor_ == kSeekForward) fwd = true;
        }
      }
      if (fwd != back) {
        seek_step_sec_ = kButtonRate;
        dir = fwd ? 1 : -1;
      }
    }
    const bool was_held = stick_seek_repeat_.dir != 0;
    if (dir == 0) {
      stick_seek_repeat_.dir = 0;
      seek_max_band_hold_sec_ = 0.f;
      if (was_held) {
        seek_gliding_ = false;
        seek_target_sec_ = seek_bar_sec_;
        seek_bar_hold_ = true;
        bump();
        out.seek = true;
        out.seek_sec = seek_bar_sec_;
      }
    } else {
      if (!was_held && !seek_bar_hold_) seek_bar_sec_ = position_sec_;
      stick_seek_repeat_.dir = dir;
      seek_gliding_ = true;
      seek_bar_hold_ = true;
      out.seek_scrubbing = true;
      advance_seek_glide(dt);
    }
    seek_glide_paint_ = was_gliding || seek_gliding_;
  };

  if (!visible_ && !controls_visible_) {
    seek_gesture();
    const bool stick_up = in.nav_up || in.stick_y > 0.55f;
    const bool stick_down = in.nav_down || in.stick_y < -0.55f;
    if (confirm && (stick_up != stick_down)) {
      rate_ = step_playback_rate(rate_, stick_up ? +1 : -1);
      out.rate_changed = true;
      out.rate = rate_;
      bump();
      return out;
    }
    if (confirm) {
      out.play_toggle = true;
    }
    return out;
  }

  auto nav = [&](int dy, int dx) {
    if (nav_cooldown_ > 0) return;
    if (controls_visible_ && screen_ == Screen::Player) {
      if (controls_edit_ == ControlsEdit::Volume && dx != 0) {
        const int pct = static_cast<int>(std::lround(volume_ * 100.f));
        // D-pad L/R: same steps as before (0–9%: ±1; 10%+: ±5).
        const int step = (pct < 10) ? 1 : 5;
        out.volume_delta = (dx > 0) ? (step / 100.f) : -(step / 100.f);
        volume_ = std::clamp(volume_ + out.volume_delta, 0.f, volume_cap_);
        if (muted_) {
          muted_ = false;
          out.mute_changed = true;
        }
        save_volume();
        bump();
        nav_cooldown_ = 0.12f;
        return;
      }
      if (controls_edit_ == ControlsEdit::FormatPick && dy != 0) {
        const int n = format_option_count();
        picker_cursor_ = (picker_cursor_ + (dy < 0 ? -1 : 1) + n) % n;
        bump();
        nav_cooldown_ = 0.15f;
        return;
      }
      if (controls_edit_ == ControlsEdit::AudioTrackPick && dy != 0) {
        const int n = std::max(1, static_cast<int>(audio_tracks_.size()));
        picker_cursor_ = (picker_cursor_ + (dy < 0 ? -1 : 1) + n) % n;
        bump();
        nav_cooldown_ = 0.15f;
        return;
      }
      // Rate uses up/down + A (see confirm) — bare stick Y must not change speed.
      if (controls_edit_ == ControlsEdit::None && dx != 0) {
        move_cursor(dx);
        nav_cooldown_ = 0.15f;
        return;
      }
      return;
    }
    if (dy != 0) {
      if (visible_ &&
          (screen_ == Screen::Browser || screen_ == Screen::Format || screen_ == Screen::AppMenu) &&
          !controls_visible_) {
        move_cursor(dy);
        nav_cooldown_ = 0.15f;
        return;
      }
    }
    if (dx != 0) {
      if (visible_ && screen_ == Screen::Format) {
        move_cursor(dx);
        nav_cooldown_ = 0.15f;
      }
    }
  };

  const bool nav_up = in.nav_up || in.stick_y > 0.55f;
  const bool nav_down = in.nav_down || in.stick_y < -0.55f;
  const bool nav_left = in.nav_left || in.stick_x < -0.55f;
  const bool nav_right = in.nav_right || in.stick_x > 0.55f;
  if (visible_ && !controls_visible_ &&
      (screen_ == Screen::Browser || screen_ == Screen::AppMenu)) {
    stick_seek_repeat_ = {};
    if (seek_gliding_) {
      seek_bar_sec_ = seek_target_sec_;
      seek_gliding_ = false;
    }
    seek_glide_paint_ = false;
    const bool was_gliding = list_gliding_;
    // Digital up/down: one step, a pause, then repeat. The highlight slides over that same interval.
    auto pump_repeat = [&](AxisRepeat& axis, int dir, float initial, float interval, auto&& fire) {
      if (dir == 0) {
        axis = {};
        return;
      }
      if (dir != axis.dir) {
        axis.dir = dir;
        axis.held = 0.f;
        axis.repeating = false;
        fire(dir);
        return;
      }
      axis.held += dt;
      const float need = axis.repeating ? interval : initial;
      if (axis.held >= need) {
        axis.held -= need;
        if (axis.held > interval) axis.held = 0.f;
        axis.repeating = true;
        fire(dir);
      }
    };
    // Cross key stays at the slow repeat. Stick tilt is 1×, then 2×, then 3× at full deflection.
    constexpr float kInitial = 0.40f;
    constexpr float kRepeat = 0.055f;
    constexpr float kDead = 0.20f;
    int scale = 1;
    int row_dir = (in.nav_up && !in.nav_down) ? -1 : (in.nav_down && !in.nav_up) ? 1 : 0;
    if (row_dir == 0) {
      const float mag = std::fabs(in.stick_y);
      if (mag > kDead) {
        const float t = std::clamp((mag - kDead) / (1.f - kDead), 0.f, 1.f);
        scale = t < (1.f / 3.f) ? 1 : t < (2.f / 3.f) ? 2 : 3;
        row_dir = in.stick_y > 0.f ? -1 : 1;
      }
    }
    if (row_dir != 0) list_row_secs_ = kRepeat / static_cast<float>(scale);
    const int page_dir = (nav_left && !nav_right) ? -1 : (nav_right && !nav_left) ? 1 : 0;
    pump_repeat(list_row_repeat_, row_dir, kInitial, kRepeat / static_cast<float>(scale),
                [&](int d) { step_list_row(d); });
    pump_repeat(list_page_repeat_, page_dir, kInitial, 0.22f, [&](int d) { page_cursor(d); });
    advance_list_glide(dt);
    list_glide_paint_ = was_gliding || list_gliding_;
  } else {
    if (list_gliding_) {
      focus_f_ = static_cast<float>(list_target_);
      clamp_list_window();
      bump();
    }
    list_gliding_ = false;
    list_glide_paint_ = false;
    list_row_repeat_ = {};
    list_page_repeat_ = {};
    if (nav_up) nav(-1, 0);
    if (nav_down) nav(1, 0);
    // Format keeps stick left/right for the row. Elsewhere the stick seeks.
    if (visible_ && screen_ == Screen::Format) {
      if (nav_left) nav(0, -1);
      if (nav_right) nav(0, 1);
    } else if (controls_visible_ && controls_edit_ == ControlsEdit::Volume) {
      if (in.nav_left) nav(0, -1);
      if (in.nav_right) nav(0, 1);
      // L-stick X: analog volume (D-pad keeps discrete steps via nav).
      constexpr float kDead = 0.20f;
      const float mag = std::fabs(in.stick_x);
      if (mag > kDead && dt > 0.f) {
        const float t = std::clamp((mag - kDead) / (1.f - kDead), 0.f, 1.f);
        // Full tilt ≈ 55%/s; light tilt is much slower.
        const float rate = (0.12f + 0.43f * t * t) * (in.stick_x > 0.f ? 1.f : -1.f);
        const float before = volume_;
        volume_ = std::clamp(volume_ + rate * dt, 0.f, volume_cap_);
        const float d = volume_ - before;
        if (std::fabs(d) > 1.0e-6f) {
          out.volume_delta += d;
          if (muted_) {
            muted_ = false;
            out.mute_changed = true;
          }
          save_volume();
          bump();
        }
      }
    } else {
      if (in.nav_left) nav(0, -1);
      if (in.nav_right) nav(0, 1);
      seek_gesture();
    }
  }

  if (controls_visible_ && (screen_ == Screen::Player || !visible_)) {
    screen_ = Screen::Player;

    // Up+A / Down+A: step playback rate (do not also seek / activate transport).
    const bool stick_up = in.nav_up || in.stick_y > 0.55f;
    const bool stick_down = in.nav_down || in.stick_y < -0.55f;
    const bool rate_chord = stick_up != stick_down;

    if (confirm) {
      if (controls_edit_ == ControlsEdit::Volume) {
        // X / A: confirm current volume (already applied live).
        close_controls_edit();
        bump();
        return out;
      }
      if (controls_edit_ == ControlsEdit::FormatPick) {
        const bool keep_open = format_menu_at(projection_, picker_cursor_) == FormatChoice::Flat;
        apply_format_index(picker_cursor_);
        out.apply_format = true;
        out.projection = projection_;
        out.stereo = stereo_;
        out.stereo_full = stereo_full_;
        if (!keep_open) close_controls_edit();
        bump();
        return out;
      }
      if (controls_edit_ == ControlsEdit::AudioTrackPick) {
        if (!audio_tracks_.empty()) {
          const int n = static_cast<int>(audio_tracks_.size());
          const int idx = std::clamp(picker_cursor_, 0, n - 1);
          audio_track_index_ = idx;
          out.apply_audio_track = true;
          out.audio_track_index = idx;
        }
        close_controls_edit();
        bump();
        return out;
      }

      if (rate_chord) {
        rate_ = step_playback_rate(rate_, stick_up ? +1 : -1);
        out.rate_changed = true;
        out.rate = rate_;
        bump();
        return out;
      }

      switch (transport_cursor_) {
        case kCuePrev: {
          if (position_sec_ <= kNearStartSec) {
            const std::string p = sibling_video(-1);
            if (!p.empty()) {
              out.open_video = true;
              out.video_path = p;
            } else {
              out.seek_start = true;
            }
          } else {
            out.seek_start = true;
          }
          break;
        }
        case kSeekBack:
        case kSeekForward:
          break;
        case kPlayPause:
          out.play_toggle = true;
          break;
        case kStop:
          out.stop = true;
          break;
        case kNextVideo: {
          const std::string p = sibling_video(+1);
          if (!p.empty()) {
            out.open_video = true;
            out.video_path = p;
          }
          break;
        }
        case kMute:
          muted_ = !muted_;
          out.mute_changed = true;
          break;
        case kVolume:
          controls_edit_ = ControlsEdit::Volume;
          pick_volume_ = volume_;
          break;
        case kAudioTrack:
          if (!audio_tracks_.empty()) {
            controls_edit_ = ControlsEdit::AudioTrackPick;
            picker_cursor_ = audio_track_index_;
          }
          break;
        case kFormat:
          controls_edit_ = ControlsEdit::FormatPick;
          pick_proj_ = projection_;
          pick_stereo_ = stereo_;
          picker_cursor_ = static_cast<int>(projection_);
          break;
        default:
          break;
      }
      bump();
    }
    return out;
  }

  if (!visible_) return out;

  if (confirm) {
    if (screen_ == Screen::Browser) {
      if (!entries_.empty() && cursor_ >= 0 && cursor_ < static_cast<int>(entries_.size())) {
        const Entry& e = entries_[static_cast<size_t>(cursor_)];
        if (network_busy()) {
          if (e.name == "..") activate();
        } else if (e.is_special && !e.url.empty()) {
          out.open_live = true;
          out.live_url = e.url;
          visible_ = false;
          bump();
        } else if (e.is_special && !e.exec.empty() && !e.is_dir) {
          out.open_desktop_app = true;
          out.desktop_app_exec = e.exec;
          out.desktop_app_args = e.exec_args;
          out.desktop_monitor_span = e.monitor_span > 0 ? e.monitor_span : 1;
          out.desktop_app_label = e.name;
          app_return_place_ = place_;
          app_return_focus_ = desktop_app_focus_;
          app_live_label_ = e.name;
          desktop_app_live_ = true;
          visible_ = false;
          bump();
        } else if (e.is_video) {
          out.open_video = true;
          out.video_path = entry_open_path(e);
          visible_ = false;
          bump();
        } else {
          activate();
        }
      }
    } else if (screen_ == Screen::AppMenu) {
      if (!entries_.empty() && cursor_ >= 0 && cursor_ < static_cast<int>(entries_.size())) {
        if (cursor_ == 0) {
          flat_seat_index_ = next_flat_scale_preset(flat_seat_index_);
          out.cycle_flat_seat = true;
          out.flat_seat_index = flat_seat_index_;
          rebuild_app_menu();
          bump();
        } else {
          out.leave_desktop_app = true;
          desktop_app_live_ = false;
          visible_ = false;
          bump();
        }
      }
    } else if (screen_ == Screen::Format) {
      activate();
      out.apply_format = true;
      out.projection = projection_;
      out.stereo = stereo_;
      out.stereo_full = stereo_full_;
    }
  }

  return out;
}

void VrMenu::publish_hud_snapshot() {
  Snapshot s;
  s.gen = gen_;
  s.visible = visible_;
  s.controls_visible = controls_visible_;
  s.seek_bar_only = seek_bar_only_;
  s.thumb_cover_sec = thumb_cover_sec_;
  s.controls_edit = controls_edit_;
  s.screen = screen_;
  if (controls_visible_) {
    s.title = media_name_.empty() ? "Playback" : media_name_;
    switch (controls_edit_) {
      case ControlsEdit::Volume:
        s.hint = vr_hints_ ? "Stick: vol  R2: OK  ○: close" : "L/R: vol  stick: analog  A: OK  B: cancel";
        break;
      case ControlsEdit::FormatPick:
      case ControlsEdit::AudioTrackPick:
        s.hint = vr_hints_ ? "Stick: pick  R2: OK  ○: close" : "Up/Down: pick  A: OK  B: cancel";
        break;
      default:
        s.hint = vr_hints_ ? "Stick: move  R2: OK  ○: close  R1: playback"
                           : "L/R: move  Up+A: faster  Down+A: slower  A: OK  B: close";
        break;
    }
  } else if (screen_ == Screen::AppMenu) {
    s.title = app_live_label_.empty() ? "アプリ" : app_live_label_;
    s.hint = vr_hints_ ? "R2: decide  ○: close" : "A: decide  B: close";
  } else if (place_ == Place::Roots) {
    s.title = "monaSphere";
    s.hint = vr_hints_ ? "R2: open  ○: back" : "A: open  B: back";
    s.root = true;
  } else if (place_ == Place::AppsList) {
    s.title = "アプリ";
    s.hint = desktop_apps_.empty()
                 ? (vr_hints_ ? "conf: live_desktop_app[N]=Name|exec  ○: back"
                              : "conf: live_desktop_app[N]=Name|exec  B: back")
                 : (vr_hints_ ? "R2: open  ○: back" : "A: open  B: back");
  } else if (place_ == Place::AppTitles) {
    if (desktop_app_focus_ >= 0 && desktop_app_focus_ < static_cast<int>(desktop_apps_.size())) {
      s.title = desktop_apps_[static_cast<size_t>(desktop_app_focus_)].name;
    } else {
      s.title = "アプリ";
    }
    s.hint = vr_hints_ ? "R2: open  ○: back" : "A: open  B: back";
  } else if (place_ == Place::NetworkHub) {
    s.title = "ネットワーク";
    s.hint = vr_hints_ ? "R2: open  ○: back" : "A: open  B: back";
  } else if (place_ == Place::NetworkList) {
    s.title = "DLNA";
    s.hint = network_busy() ? (vr_hints_ ? "読み込み中…  ○: キャンセル" : "読み込み中…  B: キャンセル")
                            : (vr_hints_ ? "R2: open  ○: back  (再入で再検索)" : "A: open  B: back  (再入で再検索)");
  } else if (place_ == Place::NetworkTree) {
    if (dlna_server_index_ >= 0 && dlna_server_index_ < static_cast<int>(dlna_servers_.size())) {
      s.title = dlna_servers_[static_cast<size_t>(dlna_server_index_)].friendly_name;
    } else {
      s.title = "DLNA";
    }
    s.hint = network_busy() ? (vr_hints_ ? "読み込み中…  ○: キャンセル" : "読み込み中…  B: キャンセル")
                            : (vr_hints_ ? "R2: open  ○: back" : "A: open  B: back");
  } else if (place_ == Place::RemovableList) {
    s.title = "USB";
    s.hint = vr_hints_ ? "R2: open  ○: back" : "A: open  B: back";
  } else if (place_ == Place::RemovableTree) {
    s.title = cwd_.filename().empty() ? cwd_.string() : cwd_.filename().string();
    s.hint = vr_hints_ ? "R2: open  ○: back" : "A: open  B: back";
  } else {
    s.title = (cwd_ == home_) ? "Home" : cwd_.filename().string();
    s.hint = vr_hints_ ? "R2: open  ○: back" : "A: open  B: back";
  }
  s.entries = entries_;
  s.cursor = cursor_;
  s.scroll = scroll_;
  s.focus = focus_f_;
  s.scroll_f = scroll_f_;
  s.projection = projection_;
  s.stereo = stereo_;
  s.stereo_full = stereo_full_;
  s.format_cursor = format_cursor_;
  s.transport_cursor = transport_cursor_;
  s.picker_cursor = picker_cursor_;
  s.playing = playing_;
  s.position_sec = (seek_gliding_ || seek_bar_hold_) ? seek_bar_sec_ : position_sec_;
  s.duration_sec = duration_sec_;
  s.media_name = media_name_;
  s.info_video_codec = info_video_codec_;
  s.info_res = info_res_;
  s.info_fps = info_fps_;
  s.info_bitrate = info_bitrate_;
  s.info_audio_codec = info_audio_codec_;
  s.info_audio_rate = info_audio_rate_;
  s.info_audio_channels = info_audio_channels_;
  s.info_hwaccel = info_hwaccel_;
  s.info_output_note = info_output_note_;
  s.audio_tracks = audio_tracks_;
  s.audio_track_index = audio_track_index_;
  s.info_display_hz = info_display_hz_;
  s.volume = volume_;
  s.muted = muted_;
  s.rate = rate_;
  s.fsr = fsr_locked_ ? FsrMode::Off : fsr_;
  s.fsr_locked = fsr_locked_;
  s.preferred_hz = preferred_hz_;
  s.display_hz = display_hz_;
  s.preview_w = preview_w_;
  s.preview_h = preview_h_;
  s.preview_frames = preview_frames_;
  s.network_loading = network_busy();
  s.network_spin_phase = dlna_spin_phase_;
  std::lock_guard lock(mu_);
  published_ = std::move(s);
}

VrMenu::Snapshot VrMenu::snapshot() const {
  std::lock_guard lock(mu_);
  return published_;
}

std::string VrMenu::highlighted_row_id() const {
  if (screen_ != Screen::Browser || entries_.empty()) return {};
  if (cursor_ < 0 || cursor_ >= static_cast<int>(entries_.size())) return {};
  const Entry& e = entries_[static_cast<size_t>(cursor_)];
  const std::string key = !e.url.empty() ? e.url : (!e.dlna_id.empty() ? e.dlna_id : e.path.string());
  return std::to_string(cursor_) + '\n' + key;
}

std::string VrMenu::highlighted_video_path() const {
  if (screen_ != Screen::Browser || entries_.empty()) return {};
  if (cursor_ < 0 || cursor_ >= static_cast<int>(entries_.size())) return {};
  const Entry& e = entries_[static_cast<size_t>(cursor_)];
  if (!e.is_video) return {};
  return entry_open_path(e);
}

}  // namespace vrp

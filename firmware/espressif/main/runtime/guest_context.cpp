#include "runtime/guest_context.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "runtime/wamr/diagnostics.h"
#include "sdkconfig.h"

namespace micropixel::runtime {

namespace {
constexpr char kTag[] = "micropixel_guest";
}

GuestContext::GuestContext(const micropixel_aot_package_t& package, device::DeviceServices& devices,
                           work::BackgroundExecutor& background_executor, std::string_view effective_locale,
                           const micropixel_system_launch_arguments_response_t& launch_arguments,
                           GuestLogSink* log_sink, AppStore* app_store)
    : devices_(devices),
      log_sink_(log_sink),
      clock_origin_us_(esp_timer_get_time()),
      events_{},
      timers_(events_, clock_origin_us_),
      sensors_(devices_.sensors(), timers_),
      gpio_(devices_.gpio(), events_, timers_),
      haptics_(devices_.haptics(), events_, timers_),
      resources_(package, background_executor, devices_.graphics()),
      audio_playback_(package, devices_.audio(), events_, clock_origin_us_),
      pcm_stream_(devices_.audio(), events_, clock_origin_us_),
      direct_surface_(devices_.graphics(), events_, clock_origin_us_),
#if CONFIG_MICROPIXEL_RASTER_KERNELS
      raster_(true),
#else
      raster_(false),
#endif
      storage_(package),
      camera_album_(app_store),
      touch_events_(events_, devices_.input(), clock_origin_us_),
      key_events_(events_, devices_.input(), clock_origin_us_),
      timer_endpoint_(*this),
      system_endpoint_(effective_locale, launch_arguments),
      storage_endpoint_(*this),
      resource_endpoint_(*this),
      random_endpoint_(*this),
      graphics_endpoint_(*this),
      input_endpoint_(*this),
      audio_endpoint_(*this),
      devices_endpoint_(*this),
      sensors_endpoint_(*this),
      gpio_endpoint_(*this),
      haptics_endpoint_(*this),
      power_info_endpoint_(*this),
      camera_endpoint_(*this),
      service_registry_(timer_endpoint_, system_endpoint_, storage_endpoint_, resource_endpoint_, random_endpoint_,
                        graphics_endpoint_, input_endpoint_, audio_endpoint_, devices_endpoint_, sensors_endpoint_,
                        gpio_endpoint_, haptics_endpoint_, power_info_endpoint_, camera_endpoint_) {
    (void)std::snprintf(app_id_.data(), app_id_.size(), "%s", reinterpret_cast<const char*>(package.app_id));
    const auto audio_result = devices_.audio().ResumeAll();
    audio_foreground_ready_ = audio_result || audio_result.error().status == MICROPIXEL_STATUS_UNSUPPORTED;
    if (!valid()) {
        ESP_LOGE(kTag,
                 "Guest service init failed: events=%u timers=%u sensors=%u gpio=%u haptics=%u resources=%u "
                 "audio=%u storage=%u foreground=%u internal_free=%zu internal_largest=%zu",
                 events_.valid(), timers_.valid(), sensors_.valid(), gpio_.valid(), haptics_.valid(),
                 resources_.valid(), audio_playback_.valid(), storage_.valid(), audio_foreground_ready_,
                 heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
}

GuestContext::~GuestContext() {
    micropixel_check_heap("GuestContext teardown begin");
    // Returns the panel to LVGL and drains in-flight Guest buffers while the
    // event queue and the release sink (this object) are still alive.
    direct_surface_.Shutdown();
    raster_.Shutdown();
    micropixel_check_heap("direct surface and raster shutdown");
    events_.Close();
    key_events_.Shutdown();
    touch_events_.Shutdown();
    sensors_.Shutdown();
    gpio_.Shutdown();
    haptics_.Shutdown();
    CameraClose();
    audio_playback_.Shutdown();
    pcm_stream_.Shutdown();
    (void)devices_.audio().StopAll();
    (void)devices_.audio().SuspendAll();
    micropixel_check_heap("before Guest graphics release");
    devices_.graphics().ReleaseGuestResources();
    micropixel_check_heap("after Guest graphics release");
    resources_.Shutdown();
    micropixel_check_heap("after Guest textures release");
}

void GuestContext::WriteLog(uint32_t level, const uint8_t* bytes, uint32_t length) {
    constexpr std::string_view kPanicPrefix = "panic: ";
    if (level == MICROPIXEL_LOG_ERROR && length > kPanicPrefix.size() &&
        std::memcmp(bytes, kPanicPrefix.data(), kPanicPrefix.size()) == 0) {
        const uint32_t copied = std::min<uint32_t>(length, last_panic_.size() - 1U);
        std::memcpy(last_panic_.data(), bytes, copied);
        last_panic_[copied] = '\0';
    }
    if (log_sink_ != nullptr) {
        log_sink_->WriteGuestLog(app_id_.data(), level, bytes, length, static_cast<uint64_t>(esp_timer_get_time()));
    }
}

bool GuestContext::Suspend(TickType_t timeout) {
    if (suspended_) {
        return true;
    }
    // First: the Guest may still be presenting until it reaches WaitEvent, and
    // the Hall snapshot below needs LVGL to own the panel again.
    direct_surface_.Suspend();
    touch_events_.Suspend();
    key_events_.Suspend();
    sensors_.Suspend();
    gpio_.Suspend();
    haptics_.Suspend();
    if (camera_opened_) {
        devices_.camera().StopPreview();
    }
    const bool timers_suspended = timers_.Suspend();
    auto audio_result = devices_.audio().SuspendAll();
    const bool audio_suspended = audio_result || audio_result.error().status == MICROPIXEL_STATUS_UNSUPPORTED;
    if (!timers_suspended || !audio_suspended || !events_.Suspend(timeout)) {
        (void)timers_.Resume();
        (void)devices_.audio().ResumeAll();
        (void)sensors_.Resume();
        (void)gpio_.Resume();
        touch_events_.Resume();
        key_events_.Resume();
        direct_surface_.Resume();
        events_.Resume();
        return false;
    }
    suspended_ = true;
    ESP_LOGI(kTag, "Guest services suspended at a WaitEvent safe point");
    return true;
}

bool GuestContext::Resume() {
    if (!suspended_) {
        return true;
    }
    micropixel_event_t resume_event{};
    resume_event.size = sizeof(resume_event);
    resume_event.event_id = MICROPIXEL_CORE_EVENT_RESUME;
    resume_event.timestamp_us = timers_.Now();
    resume_event.sequence = ++core_sequence_;
    resume_event.status = MICROPIXEL_STATUS_OK;
    if (!events_.PrepareResume(resume_event)) {
        return false;
    }
    const bool timers_resumed = timers_.Resume();
    auto audio_result = devices_.audio().ResumeAll();
    const bool audio_resumed = audio_result || audio_result.error().status == MICROPIXEL_STATUS_UNSUPPORTED;
    if (!timers_resumed || !audio_resumed) {
        // Wake the safe point even on failure. AppController immediately
        // requests stop, and a blocked Guest must be allowed to observe it.
        events_.Resume();
        return false;
    }
    const bool sensors_resumed = sensors_.Resume();
    const bool gpio_resumed = sensors_resumed && gpio_.Resume();
    if (!sensors_resumed || !gpio_resumed) {
        sensors_.Suspend();
        gpio_.Suspend();
        events_.Resume();
        return false;
    }
    touch_events_.Resume();
    key_events_.Resume();
    if (camera_opened_ && camera_preview_width_ > 0U && camera_preview_height_ > 0U) {
        (void)devices_.camera().StartPreview(camera_preview_width_, camera_preview_height_);
    }
    // Before the Guest wakes: its first frame after RESUME must be shown.
    direct_surface_.Resume();
    events_.Resume();
    suspended_ = false;
    ESP_LOGI(kTag, "Guest services resumed from the same AppSession: event=%" PRIu32, core_sequence_);
    return true;
}

bool GuestContext::RequestStop() {
    touch_events_.Suspend();
    key_events_.Suspend();
    sensors_.Suspend();
    gpio_.Suspend();
    haptics_.Suspend();
    if (camera_opened_) {
        devices_.camera().StopPreview();
    }
    (void)timers_.Suspend();
    (void)devices_.audio().SuspendAll();
    micropixel_event_t stop_event{};
    stop_event.size = sizeof(stop_event);
    stop_event.event_id = MICROPIXEL_CORE_EVENT_STOP;
    stop_event.timestamp_us = timers_.Now();
    stop_event.sequence = ++core_sequence_;
    stop_event.status = MICROPIXEL_STATUS_OK;
    const bool requested = events_.RequestStop(stop_event);
    if (requested) {
        ESP_LOGI(kTag, "Guest cooperative stop requested: event=%" PRIu32, core_sequence_);
    }
    return requested;
}

void GuestContext::ForceStop() {
    direct_surface_.Shutdown();
    touch_events_.Suspend();
    key_events_.Suspend();
    sensors_.Suspend();
    gpio_.Suspend();
    haptics_.Suspend();
    if (camera_opened_) {
        devices_.camera().StopPreview();
    }
    (void)timers_.Suspend();
    (void)devices_.audio().SuspendAll();
    events_.Close();
}

bool GuestContext::ResolveTextureForGraphics(void* context, micropixel_texture_handle_t texture_handle,
                                             device::BitmapView& view_out) {
    return context != nullptr && static_cast<GuestContext*>(context)->ResolveTexture(texture_handle, view_out);
}

bool GuestContext::RetainTextureForGraphics(void* context, micropixel_texture_handle_t texture_handle) {
    return context != nullptr && static_cast<GuestContext*>(context)->resources_.RetainSceneTexture(texture_handle);
}

void GuestContext::ReleaseTextureForGraphics(void* context, micropixel_texture_handle_t texture_handle) {
    if (context != nullptr) {
        static_cast<GuestContext*>(context)->resources_.ReleaseSceneTexture(texture_handle);
    }
}

device::TextureAccess GuestContext::GraphicsTextureAccess() {
    return device::TextureAccess{
        .context = this,
        .resolve = ResolveTextureForGraphics,
        .retain = RetainTextureForGraphics,
        .release = ReleaseTextureForGraphics,
    };
}

device::DeviceResult<micropixel_graphics_info_t> GuestContext::GraphicsInfo() const {
    auto info = devices_.graphics().GetInfo();
    if (info) {
        info->max_raster_bytes = RasterAvailable() ? device::graphics_limits::kMaxRasterBytes : 0U;
    }
    return info;
}

device::DeviceResult<void> GuestContext::GraphicsSubmit(const uint8_t* bytes, uint32_t length) {
    uint64_t touch_sample_us = touch_events_.TakeSampleForGraphics();
    const device::TextureAccess textures = GraphicsTextureAccess();
    auto result = devices_.graphics().Submit(bytes, length, textures);
    if (result) {
        touch_events_.NoteGraphicsSubmitComplete(touch_sample_us);
    }
    return result;
}

ServiceResult<micropixel_font_info_t> GuestContext::LoadFont(uint32_t resource_id) {
    auto resource = resources_.FindFont(resource_id);
    if (!resource) {
        return FailService<micropixel_font_info_t>(resource.error().status);
    }
    auto result = devices_.graphics().LoadFont(*resource);
    return result ? ServiceResult<micropixel_font_info_t>{*result}
                  : FailService<micropixel_font_info_t>(result.error().status);
}

ServiceResult<void> GuestContext::ReleaseFont(micropixel_font_handle_t font_handle) {
    auto result = devices_.graphics().ReleaseFont(font_handle);
    return result ? ServiceResult<void>{} : FailService<void>(result.error().status);
}

ServiceResult<micropixel_text_metrics_t> GuestContext::MeasureText(micropixel_font_handle_t font_handle,
                                                                   const char* text, uint32_t text_length) {
    auto result = devices_.graphics().MeasureText(font_handle, text, text_length);
    return result ? ServiceResult<micropixel_text_metrics_t>{*result}
                  : FailService<micropixel_text_metrics_t>(result.error().status);
}

ServiceResult<micropixel_camera_info_t> GuestContext::CameraGetInfo() {
    auto result = devices_.camera().GetInfo();
    if (!result) {
        return FailService<micropixel_camera_info_t>(result.error().status);
    }
    micropixel_camera_info_t info{};
    info.size = sizeof(info);
    info.available = result->available ? 1U : 0U;
    info.sensor_width = result->sensor_width;
    info.sensor_height = result->sensor_height;
    info.default_preview_width = result->default_preview_width;
    info.default_preview_height = result->default_preview_height;
    return ServiceResult<micropixel_camera_info_t>{info};
}

ServiceResult<micropixel_camera_open_response_t> GuestContext::CameraOpen(uint16_t target_width,
                                                                          uint16_t target_height) {
    auto info = devices_.camera().GetInfo();
    if (!info) {
        return FailService<micropixel_camera_open_response_t>(info.error().status);
    }
    const uint16_t width = target_width != 0U ? target_width : info->default_preview_width;
    const uint16_t height = target_height != 0U ? target_height : info->default_preview_height;
    const uint32_t needed = sizeof(micropixel_camera_capture_frame_response_t) +
                            static_cast<uint32_t>(width) * static_cast<uint32_t>(height) * 2U;
    if (width == 0U || height == 0U || needed > MICROPIXEL_CAMERA_MAX_RESPONSE_BYTES) {
        return FailService<micropixel_camera_open_response_t>(MICROPIXEL_STATUS_INVALID_ARGUMENT);
    }
    auto started = devices_.camera().StartPreview(width, height);
    if (!started) {
        return FailService<micropixel_camera_open_response_t>(started.error().status);
    }
    camera_opened_ = true;
    camera_preview_width_ = width;
    camera_preview_height_ = height;
    micropixel_camera_open_response_t out{};
    out.size = sizeof(out);
    out.width = width;
    out.height = height;
    return ServiceResult<micropixel_camera_open_response_t>{out};
}

int32_t GuestContext::CameraCaptureFrame(uint32_t timeout_ms, uint8_t* response, uint32_t response_capacity,
                                         uint32_t& response_size_out) {
    response_size_out = 0U;
    if (!camera_opened_) {
        return MICROPIXEL_STATUS_STALE_STATE;
    }
    constexpr uint32_t kHeaderBytes = sizeof(micropixel_camera_capture_frame_response_t);
    const uint32_t pixel_bytes =
        static_cast<uint32_t>(camera_preview_width_) * static_cast<uint32_t>(camera_preview_height_) * 2U;
    if (response == nullptr || response_capacity < kHeaderBytes + pixel_bytes) {
        return MICROPIXEL_STATUS_BUFFER_TOO_SMALL;
    }
    uint16_t out_w = 0U;
    uint16_t out_h = 0U;
    auto captured = devices_.camera().CapturePreviewRgb565(response + kHeaderBytes, response_capacity - kHeaderBytes,
                                                           out_w, out_h, timeout_ms > 0U ? timeout_ms : 1000U);
    if (!captured) {
        return captured.error().status;
    }
    const uint32_t actual_bytes = static_cast<uint32_t>(out_w) * static_cast<uint32_t>(out_h) * 2U;
    micropixel_camera_capture_frame_response_t header{};
    header.size = sizeof(header);
    header.width = out_w;
    header.height = out_h;
    header.pixel_bytes = actual_bytes;
    std::memcpy(response, &header, sizeof(header));
    response_size_out = kHeaderBytes + actual_bytes;
    return MICROPIXEL_STATUS_OK;
}

int32_t GuestContext::CameraCaptureJpeg(uint16_t target_width, uint16_t target_height, uint8_t quality,
                                        uint32_t timeout_ms, uint8_t* response, uint32_t response_capacity,
                                        uint32_t& response_size_out) {
    response_size_out = 0U;
    constexpr uint32_t kHeaderBytes = sizeof(micropixel_camera_capture_jpeg_response_t);
    if (response == nullptr || response_capacity <= kHeaderBytes) {
        return MICROPIXEL_STATUS_BUFFER_TOO_SMALL;
    }
    const uint16_t width = target_width != 0U ? target_width : 640U;
    const uint16_t height = target_height != 0U ? target_height : 480U;
    const uint8_t q = quality != 0U ? quality : 82U;
    auto captured = devices_.camera().CaptureJpeg(width, height, q, timeout_ms > 0U ? timeout_ms : 2000U);
    if (!captured) {
        return captured.error().status;
    }
    const device::CameraJpegBuffer& jpeg = *captured;
    if (jpeg.size() == 0U || jpeg.size() > response_capacity - kHeaderBytes) {
        return MICROPIXEL_STATUS_BUFFER_TOO_SMALL;
    }
    micropixel_camera_capture_jpeg_response_t header{};
    header.size = sizeof(header);
    header.width = jpeg.width();
    header.height = jpeg.height();
    header.jpeg_bytes = static_cast<uint32_t>(jpeg.size());
    std::memcpy(response, &header, sizeof(header));
    std::memcpy(response + kHeaderBytes, jpeg.data(), jpeg.size());
    response_size_out = kHeaderBytes + header.jpeg_bytes;
    return MICROPIXEL_STATUS_OK;
}

void GuestContext::CameraClose() {
    if (camera_opened_) {
        devices_.camera().StopPreview();
        camera_opened_ = false;
        camera_preview_width_ = 0U;
        camera_preview_height_ = 0U;
    }
}

ServiceResult<micropixel_camera_photo_save_response_t> GuestContext::CameraPhotoSave(
    const micropixel_camera_photo_save_request_t& request, const uint8_t* thumb_data, const uint8_t* jpeg_data) {
    // BundleFs::Commit() on large removable SD cards temporarily allocates two
    // catalog verification buffers (~2 MiB PSRAM). Pause CSI streaming across
    // the atomic microSD commit so ~4.3 MiB of camera DMA buffers are freed for
    // the commit, then transparently resume preview.
    const bool was_streaming = camera_opened_;
    if (was_streaming) {
        devices_.camera().StopPreview();
    }
    micropixel_camera_photo_save_response_t out{};
    const int32_t status = camera_album_.Save(request, thumb_data, jpeg_data, out);
    if (was_streaming && camera_preview_width_ > 0U && camera_preview_height_ > 0U) {
        if (!devices_.camera().StartPreview(camera_preview_width_, camera_preview_height_)) {
            camera_opened_ = false;
        }
    }
    if (status != MICROPIXEL_STATUS_OK) {
        return FailService<micropixel_camera_photo_save_response_t>(status);
    }
    return out;
}

int32_t GuestContext::CameraPhotoDelete(uint32_t photo_id) {
    const bool was_streaming = camera_opened_;
    if (was_streaming) {
        devices_.camera().StopPreview();
    }
    const int32_t status = camera_album_.Delete(photo_id);
    if (was_streaming && camera_preview_width_ > 0U && camera_preview_height_ > 0U) {
        if (!devices_.camera().StartPreview(camera_preview_width_, camera_preview_height_)) {
            camera_opened_ = false;
        }
    }
    return status;
}

}  // namespace micropixel::runtime

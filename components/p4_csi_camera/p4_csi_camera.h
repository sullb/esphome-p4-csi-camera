#pragma once

#ifdef USE_ESP32_VARIANT_ESP32P4

#include "esphome/core/component.h"
#include "esphome/core/automation.h"
#include "esphome/components/camera/camera.h"
#include "esphome/core/helpers.h"

#include <functional>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "driver/jpeg_encode.h"

// Forward declaration only: the i2c component is not always present (see USE_I2C in the .cpp).
namespace esphome::i2c {
class I2CBus;
}

namespace esphome {
namespace p4_csi_camera {

using namespace esphome::camera;

class P4CSICamera;

// Frame buffer wrapper
struct P4CameraFrameBuffer {
  uint8_t *data{nullptr};
  size_t length{0};
  size_t width{0};
  size_t height{0};
};

// CameraImage implementation
class P4CSICameraImage : public camera::CameraImage {
 public:
  P4CSICameraImage(P4CameraFrameBuffer *buffer, uint8_t requesters);
  uint8_t *get_data_buffer() override;
  size_t get_data_length() override;
  bool was_requested_by(camera::CameraRequester requester) const override;
 protected:
  P4CameraFrameBuffer *buffer_;
  uint8_t requesters_;
};

// CameraImageReader implementation
class P4CSICameraImageReader : public camera::CameraImageReader {
 public:
  P4CSICameraImageReader() {}
  ~P4CSICameraImageReader() {}
  void set_image(std::shared_ptr<camera::CameraImage> image) override;
  size_t available() const override;
  uint8_t *peek_data_buffer() override;
  void consume_data(size_t consumed) override;
  void return_image() override;
 protected:
  std::shared_ptr<P4CSICameraImage> image_;
  size_t offset_{0};
};

// Main Camera Component
class P4CSICamera : public camera::Camera {
 public:
  P4CSICamera();

  void set_data_lanes(uint8_t lanes) { this->data_lanes_ = lanes; }
  void set_max_update_interval(uint32_t interval) { this->max_update_interval_ = interval; }
  void set_idle_update_interval(uint32_t interval) { this->idle_update_interval_ = interval; }
  void set_reset_pin(int8_t pin) { this->reset_pin_ = pin; }
  void set_power_pin(int8_t pin) { this->power_pin_ = pin; }
  void set_jpeg_quality(uint8_t quality) { this->jpeg_quality_ = quality; }
  void set_i2c_bus(i2c::I2CBus *bus) { this->i2c_bus_ = bus; }
  void set_extern_ldo(bool v) { this->extern_ldo_ = v; }
  void set_vertical_flip(bool flip) { this->vertical_flip_ = flip; }
  void set_horizontal_flip(bool flip) { this->horizontal_flip_ = flip; }

  // Runtime setters (apply immediately via V4L2 if initialized)
  void set_jpeg_quality_runtime(uint8_t quality);
  void set_vertical_flip_runtime(bool flip);
  void set_horizontal_flip_runtime(bool flip);

  uint8_t get_jpeg_quality() const { return this->jpeg_quality_; }
  bool get_vertical_flip() const { return this->vertical_flip_; }
  bool get_horizontal_flip() const { return this->horizontal_flip_; }

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  void start_stream(camera::CameraRequester requester) override;
  void stop_stream(camera::CameraRequester requester) override;
  void request_image(camera::CameraRequester requester) override;
  void add_listener(camera::CameraListener *listener) override;
  void add_image_callback(std::function<void(std::shared_ptr<camera::CameraImage>)> &&callback);
  camera::CameraImageReader *create_image_reader() override;

  // Live preview for a display (LVGL). While preview is on, the component holds
  // the newest frame and passes it to the callback (raw RGB565, width, height).
  // nullptr means the frame is no longer valid. Everything runs in the main loop,
  // so LVGL may draw the frame directly.
  void set_preview(bool on);
  bool get_preview() const { return this->preview_; }
  void set_preview_interval(uint32_t ms) { this->preview_interval_ = ms; }
  void set_preview_callback(std::function<void(const uint8_t *, uint16_t, uint16_t)> &&cb) {
    this->preview_cb_ = std::move(cb);
  }
  bool is_streaming() const { return this->stream_on_; }

 protected:
  bool has_requested_image_() const;
  bool start_capture_();
  void stop_capture_();
  void requeue_(int index);
  void release_preview_(bool requeue);

  // Configuration
  uint8_t data_lanes_{2};
  int8_t reset_pin_{-1};
  int8_t power_pin_{-1};
  uint32_t max_update_interval_{500};
  uint32_t idle_update_interval_{10000};
  uint8_t jpeg_quality_{40};
  bool vertical_flip_{false};
  bool horizontal_flip_{false};
  i2c::I2CBus *i2c_bus_{nullptr};
  bool extern_ldo_{false};

  // V4L2 video device
  int video_fd_{-1};
  uint8_t *frame_buffers_[6]{};
  size_t frame_buf_size_{0};
  uint16_t frame_width_{0};
  uint16_t frame_height_{0};

  // JPEG encoder
  jpeg_encoder_handle_t jpeg_handle_{nullptr};
  uint8_t *jpeg_out_buf_{nullptr};
  size_t jpeg_out_buf_size_{0};
  uint8_t *encode_src_buf_{nullptr};
  P4CameraFrameBuffer jpeg_buffer_;

  // State
  bool initialized_{false};
  std::shared_ptr<P4CSICameraImage> current_image_;
  uint8_t single_requesters_{0};
  uint8_t stream_requesters_{0};
  uint64_t last_update_{0};

  // Stream only runs while someone wants frames
  bool stream_on_{false};
  uint32_t stream_started_{0};
  uint32_t last_wanted_{0};
  uint32_t last_start_try_{0};
  bool preview_{false};
  int held_index_{-1};
  uint32_t last_preview_{0};
  uint32_t preview_interval_{250};
  std::function<void(const uint8_t *, uint16_t, uint16_t)> preview_cb_;

  // Callbacks
  CallbackManager<void(std::shared_ptr<camera::CameraImage>)> new_image_callback_{};
  std::vector<camera::CameraListener *> listeners_;
};

extern P4CSICamera *global_p4_csi_camera;

}  // namespace p4_csi_camera
}  // namespace esphome

// Include platform headers so codegen can find the classes
#include "p4_csi_camera_number.h"
#include "p4_csi_camera_switch.h"

#endif  // USE_ESP32_VARIANT_ESP32P4

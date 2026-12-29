#include "p4_csi_camera.h"

#ifdef USE_ESP32_VARIANT_ESP32P4

#include "esphome/core/log.h"
#include "esphome/core/hal.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "esp_task_wdt.h"
#include "linux/videodev2.h"
#include "driver/jpeg_encode.h"
#include "driver/i2c_master.h"
#ifdef USE_I2C
#include "esphome/components/i2c/i2c_bus.h"
#endif

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <string.h>
#include <unistd.h>

#include "ov02c10.h"

// The OV02C10 driver only registers itself through a linker section. Without a
// reference the linker drops ov02c10_sensor.c.obj from the library and esp_video
// finds no sensor (/dev/video0 is missing, VIDIOC_G_FMT fails).
extern "C" __attribute__((used)) void *const p4_csi_camera_keep_ov02c10 = (void *) &ov02c10_detect;

namespace esphome {
namespace p4_csi_camera {

static const char *const TAG = "p4_csi_camera";

static constexpr int NUM_FRAME_BUFFERS = 4;
// How long the stream stays on after the last request for a frame.
static constexpr uint32_t IDLE_STOP_MS = 5000;
// After starting, let auto exposure settle before taking a photo.
static constexpr uint32_t SETTLE_MS = 800;
static constexpr uint16_t SENSOR_WIDTH = 1928;
static constexpr uint16_t SENSOR_HEIGHT = 1092;

P4CSICamera *global_p4_csi_camera = nullptr;  // NOLINT

// ===========================================================================
// P4CSICameraImage
// ===========================================================================

P4CSICameraImage::P4CSICameraImage(P4CameraFrameBuffer *buffer, uint8_t requesters)
    : buffer_(buffer), requesters_(requesters) {}

uint8_t *P4CSICameraImage::get_data_buffer() { return this->buffer_->data; }
size_t P4CSICameraImage::get_data_length() { return this->buffer_->length; }
bool P4CSICameraImage::was_requested_by(camera::CameraRequester requester) const {
  return this->requesters_ & (1 << (uint8_t)requester);
}

// ===========================================================================
// P4CSICameraImageReader
// ===========================================================================

void P4CSICameraImageReader::set_image(std::shared_ptr<camera::CameraImage> image) {
  this->image_ = std::static_pointer_cast<P4CSICameraImage>(image);
  this->offset_ = 0;
}
size_t P4CSICameraImageReader::available() const {
  if (!this->image_) return 0;
  return this->image_->get_data_length() - this->offset_;
}
uint8_t *P4CSICameraImageReader::peek_data_buffer() {
  if (!this->image_) return nullptr;
  return this->image_->get_data_buffer() + this->offset_;
}
void P4CSICameraImageReader::consume_data(size_t consumed) { this->offset_ += consumed; }
void P4CSICameraImageReader::return_image() {
  this->image_.reset();
  this->offset_ = 0;
}

// ===========================================================================
// P4CSICamera
// ===========================================================================

P4CSICamera::P4CSICamera() { global_p4_csi_camera = this; }

void P4CSICamera::setup() {
  ESP_LOGI(TAG, "Setting up ESP32-P4 CSI Camera (OV02C10) via esp_video...");
  ESP_LOGI(TAG, "  Data lanes: %d", this->data_lanes_);
  ESP_LOGI(TAG, "  Max update interval: %u ms", (unsigned) this->max_update_interval_);

  // Step 1: Initialize the video subsystem (handles CSI + ISP + sensor detection)
  esp_video_init_csi_config_t csi_config = {};
#ifdef USE_I2C
  if (this->i2c_bus_ != nullptr) {
    // Share ESPHome's existing bus (touch, audio codec and RTC are on it too).
    int port = static_cast<i2c::InternalI2CBus *>(this->i2c_bus_)->get_port();
    i2c_master_bus_handle_t bus_handle = nullptr;
    esp_err_t berr = i2c_master_get_bus_handle((i2c_port_num_t) port, &bus_handle);
    if (berr != ESP_OK || bus_handle == nullptr) {
      ESP_LOGE(TAG, "I2C bus (port %d) not found: %s", port, esp_err_to_name(berr));
      this->mark_failed();
      return;
    }
    ESP_LOGI(TAG, "  Shared I2C bus, port %d", port);
    csi_config.sccb_config.init_sccb = false;
    csi_config.sccb_config.i2c_handle = bus_handle;
  } else
#endif
  {
    csi_config.sccb_config.init_sccb = true;  // Let esp_video manage sensor I2C
    csi_config.sccb_config.i2c_config.port = 0;  // Port 0 - same as where sensor lives
    csi_config.sccb_config.i2c_config.scl_pin = (gpio_num_t)8;
    csi_config.sccb_config.i2c_config.sda_pin = (gpio_num_t)7;
  }
  csi_config.dont_init_ldo = this->extern_ldo_;
  csi_config.sccb_config.freq = 100000;
  csi_config.reset_pin = (gpio_num_t)-1;  // No reset pin
  csi_config.pwdn_pin = (gpio_num_t)-1;   // No power down pin

  esp_video_init_config_t cam_config = {};
  cam_config.csi = &csi_config;

  esp_err_t err = esp_video_init(&cam_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_video_init failed: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  ESP_LOGI(TAG, "esp_video initialized successfully");

  // Try multiple device paths
  const char *dev_paths[] = {"/dev/video0", "/dev/video1", "/dev/video2", "/dev/video10", "/dev/video20"};
  for (int i = 0; i < 5; i++) {
    int fd = open(dev_paths[i], O_RDONLY | O_NONBLOCK, 0);
    if (fd >= 0) {
      ESP_LOGI(TAG, "Found video device at %s (fd=%d)", dev_paths[i], fd);
      this->video_fd_ = fd;
      break;
    } else {
      ESP_LOGD(TAG, "  %s: not found (errno=%d)", dev_paths[i], errno);
    }
  }

  if (this->video_fd_ < 0) {
    ESP_LOGE(TAG, "No video device found at any path");
    this->mark_failed();
    return;
  }

  // Step 3: Set the pixel format to RGB565
  struct v4l2_format fmt = {};
  fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (ioctl(this->video_fd_, VIDIOC_G_FMT, &fmt) != 0) {
    ESP_LOGE(TAG, "VIDIOC_G_FMT failed");
    this->mark_failed();
    return;
  }

  ESP_LOGI(TAG, "Default format: %ux%u, pixfmt=0x%08x",
           (unsigned) fmt.fmt.pix.width, (unsigned) fmt.fmt.pix.height, (unsigned) fmt.fmt.pix.pixelformat);

  // Log the pixel format as a FourCC string for readability
  char fourcc[5] = {};
  fourcc[0] = (fmt.fmt.pix.pixelformat >> 0) & 0xFF;
  fourcc[1] = (fmt.fmt.pix.pixelformat >> 8) & 0xFF;
  fourcc[2] = (fmt.fmt.pix.pixelformat >> 16) & 0xFF;
  fourcc[3] = (fmt.fmt.pix.pixelformat >> 24) & 0xFF;
  ESP_LOGI(TAG, "Default pixfmt FourCC: '%s'", fourcc);

  // Request RGB565 output format
  fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
  if (ioctl(this->video_fd_, VIDIOC_S_FMT, &fmt) != 0) {
    ESP_LOGW(TAG, "VIDIOC_S_FMT RGB565 failed, using default format");
  }

  // Re-read format to see what we actually got
  if (ioctl(this->video_fd_, VIDIOC_G_FMT, &fmt) == 0) {
    fourcc[0] = (fmt.fmt.pix.pixelformat >> 0) & 0xFF;
    fourcc[1] = (fmt.fmt.pix.pixelformat >> 8) & 0xFF;
    fourcc[2] = (fmt.fmt.pix.pixelformat >> 16) & 0xFF;
    fourcc[3] = (fmt.fmt.pix.pixelformat >> 24) & 0xFF;
    ESP_LOGI(TAG, "Actual format after S_FMT: %ux%u, pixfmt='%s' (0x%08x)",
             (unsigned) fmt.fmt.pix.width, (unsigned) fmt.fmt.pix.height, fourcc, (unsigned) fmt.fmt.pix.pixelformat);
  }

  this->frame_width_ = fmt.fmt.pix.width;
  this->frame_height_ = fmt.fmt.pix.height;
  ESP_LOGI(TAG, "Using format: %dx%d", this->frame_width_, this->frame_height_);

  // Step 4: Request frame buffers
  struct v4l2_requestbuffers req = {};
  req.count = NUM_FRAME_BUFFERS;
  req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  req.memory = V4L2_MEMORY_MMAP;

  if (ioctl(this->video_fd_, VIDIOC_REQBUFS, &req) != 0) {
    ESP_LOGE(TAG, "VIDIOC_REQBUFS failed");
    this->mark_failed();
    return;
  }

  // Step 5: Map frame buffers
  for (int i = 0; i < NUM_FRAME_BUFFERS; i++) {
    struct v4l2_buffer buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = i;

    if (ioctl(this->video_fd_, VIDIOC_QUERYBUF, &buf) != 0) {
      ESP_LOGE(TAG, "VIDIOC_QUERYBUF failed for buf %d", i);
      this->mark_failed();
      return;
    }

    this->frame_buffers_[i] = (uint8_t *)mmap(NULL, buf.length,
        PROT_READ | PROT_WRITE, MAP_SHARED, this->video_fd_, buf.m.offset);
    if (this->frame_buffers_[i] == nullptr) {
      ESP_LOGE(TAG, "mmap failed for buf %d", i);
      this->mark_failed();
      return;
    }
    this->frame_buf_size_ = buf.length;

    // Queue the buffer
    if (ioctl(this->video_fd_, VIDIOC_QBUF, &buf) != 0) {
      ESP_LOGE(TAG, "VIDIOC_QBUF failed for buf %d", i);
      this->mark_failed();
      return;
    }
  }

  ESP_LOGI(TAG, "Mapped %d frame buffers (%d bytes each)", NUM_FRAME_BUFFERS, this->frame_buf_size_);

  // Step 6: Start streaming
  int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (ioctl(this->video_fd_, VIDIOC_STREAMON, &type) != 0) {
    ESP_LOGE(TAG, "VIDIOC_STREAMON failed");
    this->mark_failed();
    return;
  }
  ESP_LOGI(TAG, "Video streaming started!");
  this->stream_on_ = true;
  this->stream_started_ = millis();
  this->last_wanted_ = millis();

  // By default VIDIOC_DQBUF waits for the next frame (up to 130 ms) and blocks
  // the main loop. With a timeout of 0 it returns at once.
  struct timeval geen_wachttijd = {};
  if (ioctl(this->video_fd_, VIDIOC_S_DQBUF_TIMEOUT, &geen_wachttijd) != 0) {
    ESP_LOGW(TAG, "VIDIOC_S_DQBUF_TIMEOUT failed");
  }

  // Note: Flip/mirror is applied in software during the loop() frame processing.
  // V4L2_CID_VFLIP/HFLIP are not supported by this sensor driver.

  // Note: Auto White Balance is handled by the esp_ipa (Image Processing Algorithm)
  // component via CONFIG_ESP_VIDEO_ENABLE_ISP_PIPELINE_CONTROLLER.
  // No manual V4L2 AWB control needed.

  // Step 7: Init JPEG encoder
  jpeg_encode_engine_cfg_t jpeg_cfg = {};
  jpeg_cfg.timeout_ms = 1000;
  err = jpeg_new_encoder_engine(&jpeg_cfg, &this->jpeg_handle_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "JPEG encoder init failed: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }

  // Allocate JPEG output buffer using the JPEG encoder's aligned allocator
  this->jpeg_out_buf_size_ = this->frame_buf_size_;
  jpeg_encode_memory_alloc_cfg_t mem_cfg = {};
  mem_cfg.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER;
  this->jpeg_out_buf_ = (uint8_t *)jpeg_alloc_encoder_mem(this->jpeg_out_buf_size_, &mem_cfg, &this->jpeg_out_buf_size_);
  if (!this->jpeg_out_buf_) {
    ESP_LOGE(TAG, "Failed to alloc JPEG output buffer");
    this->mark_failed();
    return;
  }

  this->jpeg_buffer_.data = this->jpeg_out_buf_;
  this->jpeg_buffer_.width = this->frame_width_;
  this->jpeg_buffer_.height = this->frame_height_;

  this->initialized_ = true;
  ESP_LOGI(TAG, "Camera initialized successfully! Streaming %dx%d", this->frame_width_, this->frame_height_);
}

bool P4CSICamera::start_capture_() {
  // Na STREAMOFF heeft esp_video alle buffers teruggenomen: opnieuw aanbieden.
  for (int i = 0; i < NUM_FRAME_BUFFERS; i++) this->requeue_(i);
  int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (ioctl(this->video_fd_, VIDIOC_STREAMON, &type) != 0) {
    ESP_LOGE(TAG, "VIDIOC_STREAMON failed: errno=%d", errno);
    return false;
  }
  this->stream_on_ = true;
  this->stream_started_ = millis();
  this->held_index_ = -1;
  ESP_LOGI(TAG, "Stream on");
  return true;
}

void P4CSICamera::stop_capture_() {
  this->release_preview_(false);
  int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (ioctl(this->video_fd_, VIDIOC_STREAMOFF, &type) != 0) {
    ESP_LOGE(TAG, "VIDIOC_STREAMOFF failed: errno=%d", errno);
    this->last_wanted_ = millis();  // try again later
    return;
  }
  this->stream_on_ = false;
  ESP_LOGI(TAG, "Stream off");
}

void P4CSICamera::requeue_(int index) {
  struct v4l2_buffer buf = {};
  buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  buf.memory = V4L2_MEMORY_MMAP;
  buf.index = index;
  if (ioctl(this->video_fd_, VIDIOC_QBUF, &buf) != 0) {
    ESP_LOGW(TAG, "VIDIOC_QBUF failed for buf %d: errno=%d", index, errno);
  }
}

void P4CSICamera::release_preview_(bool requeue) {
  if (this->held_index_ < 0) return;
  if (this->preview_cb_) this->preview_cb_(nullptr, 0, 0);
  if (requeue) this->requeue_(this->held_index_);
  this->held_index_ = -1;
}

void P4CSICamera::set_preview(bool on) {
  if (on == this->preview_) return;
  this->preview_ = on;
  this->last_preview_ = 0;
  if (!on) this->release_preview_(this->stream_on_);
  ESP_LOGI(TAG, "Live preview %s", on ? "on" : "off");
}

void P4CSICamera::loop() {
  if (!this->initialized_) return;

  uint32_t now = millis();

  bool needs_image = this->has_requested_image_();
  bool streaming = this->stream_requesters_ != 0;
  bool want = needs_image || streaming || this->preview_;
  if (want) this->last_wanted_ = now;

  // The stream (sensor, ISP, auto exposure) only runs while someone wants
  // frames. When idle the camera does nothing.
  if (!this->stream_on_) {
    if (!want) return;
    if (now - this->last_start_try_ < 2000) return;
    this->last_start_try_ = now;
    if (!this->start_capture_()) return;
  } else if (!want) {
    if (now - this->last_wanted_ > IDLE_STOP_MS) this->stop_capture_();
    return;
  }

  // A photo (single or stream) at max_framerate, and only once exposure has
  // settled after starting. The live preview may start at once.
  bool jpeg_due = (needs_image || streaming) && (now - this->last_update_ >= this->max_update_interval_) &&
                  (now - this->stream_started_ >= SETTLE_MS);
  bool preview_due = this->preview_ && (now - this->last_preview_ >= this->preview_interval_);
  if (!jpeg_due && !preview_due) return;

  // Dequeue all ready frames and keep only the newest. DQBUF does not wait
  // (see setup); no frame ready means: try again next loop.
  struct v4l2_buffer buf = {};
  bool have = false;
  for (int n = 0; n < NUM_FRAME_BUFFERS; n++) {
    struct v4l2_buffer next = {};
    next.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    next.memory = V4L2_MEMORY_MMAP;
    if (ioctl(this->video_fd_, VIDIOC_DQBUF, &next) != 0) break;
    if (have) this->requeue_(buf.index);
    buf = next;
    have = true;
  }
  if (!have) return;

  uint8_t *frame_data = this->frame_buffers_[buf.index];
  size_t frame_size = buf.bytesused > 0 ? buf.bytesused : this->frame_buf_size_;

  // Apply software white balance correction to RGB565 data
  // The ISP demosaic produces green-biased output without AWB.
  // RGB565 layout: RRRR RGGG GGGB BBBB (big-endian: high byte first)
  // On little-endian (ESP32-P4): byte[0] = GGGB BBBB, byte[1] = RRRR RGGG
  {
    uint16_t *pixels = (uint16_t *)frame_data;
    size_t num_pixels = frame_size / 2;

    // The software white balance (R x1.3, G x0.9, B x1.3) was removed:
    // the ISP now handles white balance, exposure and gamma via esp_ipa
    // (ov02c10_ipa/ov02c10_default.json).
    (void) num_pixels;

    // Software vertical flip (swap rows top-to-bottom)
    if (this->vertical_flip_) {
      uint16_t *row_buf = (uint16_t *)alloca(this->frame_width_ * 2);
      for (int y = 0; y < this->frame_height_ / 2; y++) {
        uint16_t *top = pixels + y * this->frame_width_;
        uint16_t *bot = pixels + (this->frame_height_ - 1 - y) * this->frame_width_;
        memcpy(row_buf, top, this->frame_width_ * 2);
        memcpy(top, bot, this->frame_width_ * 2);
        memcpy(bot, row_buf, this->frame_width_ * 2);
      }
    }

    // Software horizontal flip (mirror each row)
    if (this->horizontal_flip_) {
      for (int y = 0; y < this->frame_height_; y++) {
        uint16_t *row = pixels + y * this->frame_width_;
        for (int x = 0; x < this->frame_width_ / 2; x++) {
          uint16_t tmp = row[x];
          row[x] = row[this->frame_width_ - 1 - x];
          row[this->frame_width_ - 1 - x] = tmp;
        }
      }
    }
  }

  // Live preview: hold this frame until the next one is there.
  if (this->preview_) {
    int old = this->held_index_;
    this->held_index_ = buf.index;
    this->last_preview_ = now;
    if (this->preview_cb_) this->preview_cb_(frame_data, this->frame_width_, this->frame_height_);
    if (old >= 0) this->requeue_(old);
  }

  if (!jpeg_due) {
    if (!this->preview_) this->requeue_(buf.index);
    return;
  }

  // Encode directly from the V4L2 buffer (hardware JPEG encoder uses DMA, fast)
  jpeg_encode_cfg_t enc_cfg = {};
  enc_cfg.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
  enc_cfg.sub_sample = JPEG_DOWN_SAMPLING_YUV420;
  enc_cfg.image_quality = this->jpeg_quality_;
  enc_cfg.width = this->frame_width_;
  enc_cfg.height = this->frame_height_;

  uint32_t jpeg_size = 0;
  esp_err_t err = jpeg_encoder_process(this->jpeg_handle_, &enc_cfg,
                                       frame_data, frame_size,
                                       this->jpeg_out_buf_, this->jpeg_out_buf_size_,
                                       &jpeg_size);

  // Return the buffer after encoding (the live preview still holds it)
  if (!this->preview_) this->requeue_(buf.index);

  if (err != ESP_OK) {
    ESP_LOGW(TAG, "JPEG encode failed: %s", esp_err_to_name(err));
    return;
  }

  this->jpeg_buffer_.length = (size_t)jpeg_size;
  this->last_update_ = now;

  ESP_LOGD(TAG, "Frame: %dx%d, JPEG: %u bytes", this->frame_width_, this->frame_height_, (unsigned) jpeg_size);

  if (needs_image || streaming) {
    uint8_t requesters = this->single_requesters_ | this->stream_requesters_;
    this->single_requesters_ = 0;

    auto image = std::make_shared<P4CSICameraImage>(&this->jpeg_buffer_, requesters);
    this->current_image_ = image;
    this->new_image_callback_.call(image);
    for (auto *listener : this->listeners_) {
      listener->on_camera_image(image);
    }
    this->current_image_.reset();
  }
}

void P4CSICamera::dump_config() {
  ESP_LOGCONFIG(TAG, "ESP32-P4 CSI Camera (OV02C10):");
  ESP_LOGCONFIG(TAG, "  Resolution: %dx%d", this->frame_width_, this->frame_height_);
  ESP_LOGCONFIG(TAG, "  Data Lanes: %d", this->data_lanes_);
  ESP_LOGCONFIG(TAG, "  Max Update Interval: %u ms", (unsigned) this->max_update_interval_);
  ESP_LOGCONFIG(TAG, "  Initialized: %s", this->initialized_ ? "YES" : "NO");
}

// Camera interface
void P4CSICamera::start_stream(camera::CameraRequester requester) {
  this->stream_requesters_ |= (1 << (uint8_t)requester);
}
void P4CSICamera::stop_stream(camera::CameraRequester requester) {
  this->stream_requesters_ &= ~(1 << (uint8_t)requester);
}
void P4CSICamera::request_image(camera::CameraRequester requester) {
  this->single_requesters_ |= (1 << (uint8_t)requester);
}
void P4CSICamera::add_listener(camera::CameraListener *listener) {
  this->listeners_.push_back(listener);
}
void P4CSICamera::add_image_callback(
    std::function<void(std::shared_ptr<camera::CameraImage>)> &&callback) {
  this->new_image_callback_.add(std::move(callback));
}
camera::CameraImageReader *P4CSICamera::create_image_reader() {
  return new P4CSICameraImageReader();
}
bool P4CSICamera::has_requested_image_() const {
  return this->single_requesters_ != 0;
}

void P4CSICamera::set_jpeg_quality_runtime(uint8_t quality) {
  this->jpeg_quality_ = quality;
  ESP_LOGI(TAG, "JPEG quality set to %d", quality);
}

void P4CSICamera::set_vertical_flip_runtime(bool flip) {
  this->vertical_flip_ = flip;
  ESP_LOGI(TAG, "Vertical flip set to %s", flip ? "ON" : "OFF");
}

void P4CSICamera::set_horizontal_flip_runtime(bool flip) {
  this->horizontal_flip_ = flip;
  ESP_LOGI(TAG, "Horizontal flip set to %s", flip ? "ON" : "OFF");
}

}  // namespace p4_csi_camera
}  // namespace esphome

#endif  // USE_ESP32_VARIANT_ESP32P4

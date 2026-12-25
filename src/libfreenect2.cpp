/*
 * This file is part of the OpenKinect Project. http://www.openkinect.org
 *
 * Copyright (c) 2014 individual OpenKinect contributors. See the CONTRIB file
 * for details.
 *
 * This code is licensed to you under the terms of the Apache License, version
 * 2.0, or, at your option, the terms of the GNU General Public License,
 * version 2.0. See the APACHE20 and GPL2 files for the text of the licenses,
 * or the following URLs:
 * http://www.apache.org/licenses/LICENSE-2.0
 * http://www.gnu.org/licenses/gpl-2.0.txt
 *
 * If you redistribute this file in source form, modified or unmodified, you
 * may:
 *   1) Leave this header intact and distribute it under the same terms,
 *      accompanying it with the APACHE20 and GPL20 files, or
 *   2) Delete the Apache 2.0 clause and accompany it with the GPL2 file, or
 *   3) Delete the GPL v2 clause and accompany it with the APACHE20 file
 * In all cases you must keep the copyright notice intact and include a copy
 * of the CONTRIB file.
 *
 * Binary distributions must follow the binary distribution requirements of
 * either License.
 */

/** @file libfreenect2.cpp Freenect2 devices and processing implementation. */

#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <libusb.h>
#include <limits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#include <libfreenect2/libfreenect2.hpp>
#include <libfreenect2/calibration_profile.h>

#include <libfreenect2/usb/error.h>
#include <libfreenect2/usb/event_loop.h>
#include <libfreenect2/usb/transfer_pool.h>
#include <libfreenect2/depth_packet_processor.h>
#include <libfreenect2/rgb_packet_processor.h>
#include <libfreenect2/protocol/usb_control.h>
#include <libfreenect2/protocol/command.h>
#include <libfreenect2/protocol/response.h>
#include <libfreenect2/protocol/command_transaction.h>
#include <libfreenect2/logging.h>
#include <libfreenect2/recording_loader.h>
#include <libfreenect2/recording_utils.h>
#include <libfreenect2/threading.h>
#include <libfreenect2/timing.h>

namespace libfreenect2
{
using namespace libfreenect2;
using namespace libfreenect2::usb;
using namespace libfreenect2::protocol;

std::string getVersion()
{
  return LIBFREENECT2_VERSION;
}

uint32_t getApiVersion()
{
  return LIBFREENECT2_API_VERSION;
}

std::string getBuildRevision()
{
  return LIBFREENECT2_BUILD_REVISION;
}

StreamRuntimeStatistics::StreamRuntimeStatistics()
    : decoded_frames(0), status_error_frames(0), sequence_gaps(0), last_sequence(0),
      last_device_timestamp(0), last_arrival_timestamp_us(0)
{
}

DeviceRuntimeStatistics::DeviceRuntimeStatistics()
    : start_attempts(0), successful_starts(0), stop_calls(0), disconnect_events(0),
      transfer_stall_events(0)
{
}

template <typename UnsignedT> bool parseUnsignedDecimal(const char* text, UnsignedT* value)
{
  if (text == NULL || text[0] == '\0' || text[0] == '-')
    return false;

  errno = 0;
  char* end = NULL;
  const unsigned long long parsed = strtoull(text, &end, 10);
  if (errno == ERANGE || end == text || *end != '\0' ||
      parsed > static_cast<unsigned long long>(std::numeric_limits<UnsignedT>::max()))
    return false;

  *value = static_cast<UnsignedT>(parsed);
  return true;
}

void overrideUnsignedFromEnvironment(const char* name, unsigned* value)
{
  const char* text = std::getenv(name);
  if (text == NULL)
    return;

  unsigned parsed = 0;
  if (parseUnsignedDecimal(text, &parsed) && parsed != 0)
  {
    *value = parsed;
  }
  else
  {
    LOG_WARNING << "ignoring invalid positive integer in " << name;
  }
}

/*
For detailed analysis see https://github.com/OpenKinect/libfreenect2/issues/144

The following discussion is in no way authoritative. It is the current best
explanation considering the hardcoded parameters and decompiled code.

p0 tables are the "initial shift" of phase values, as in US8587771 B2.

Three p0 tables are used for "disamgibuation" in the first half of stage 2
processing.

At the end of stage 2 processing:

phase_final is the phase shift used to compute the travel distance.

What is being measured is max_depth (d), the total travel distance of the
reflected ray.

But what we want is depth_fit (z), the distance from reflection to the XY
plane. There are two issues: the distance before reflection is not needed;
and the measured ray is not normal to the XY plane.

Suppose L is the distance between the light source and the focal point (a
fixed constant), and xu,yu is the undistorted and normalized coordinates for
each measured pixel at unit depth.

Through some derivation, we have

    z = (d*d - L*L)/(d*sqrt(xu*xu + yu*yu + 1) - xu*L)/2.

The expression in stage 2 processing is a variant of this, with the term
`-L*L` removed. Detailed derivation can be found in the above issue.

Here, the two terms `sqrt(xu*xu + yu*yu + 1)` and `xu` requires undistorted
coordinates, which is hard to compute in real-time because the inverse of
radial and tangential distortion has no analytical solutions and requires
numeric methods to solve. Thus these two terms are precomputed once and
their variants are stored as ztable and xtable respectively.

Even though x/ztable is derived with undistortion, they are only used to
correct the effect of distortion on the z value. Image warping is needed for
correcting distortion on x-y value, which happens in registration.cpp.
*/
struct IrCameraTables : Freenect2Device::IrCameraParams
{
  std::vector<float> xtable;
  std::vector<float> ztable;
  std::vector<short> lut;

  IrCameraTables(const Freenect2Device::IrCameraParams& parent)
      : Freenect2Device::IrCameraParams(parent), xtable(DepthPacketProcessor::TABLE_SIZE),
        ztable(DepthPacketProcessor::TABLE_SIZE), lut(DepthPacketProcessor::LUT_SIZE)
  {
    const double scaling_factor = 8192;
    const double unambigious_dist = 6250.0 / 3;
    size_t divergence = 0;
    for (size_t i = 0; i < DepthPacketProcessor::TABLE_SIZE; i++)
    {
      size_t xi = i % 512;
      size_t yi = i / 512;
      double xd = (xi + 0.5 - cx) / fx;
      double yd = (yi + 0.5 - cy) / fy;
      double xu, yu;
      divergence += !undistort(xd, yd, xu, yu);
      xtable[i] = scaling_factor * xu;
      ztable[i] = unambigious_dist / sqrt(xu * xu + yu * yu + 1);
    }

    if (divergence > 0)
      LOG_ERROR << divergence << " pixels in x/ztable have incorrect undistortion.";

    short y = 0;
    for (int x = 0; x < 1024; x++)
    {
      unsigned inc = 1 << (x / 128 - (x >= 128));
      lut[x] = y;
      lut[1024 + x] = -y;
      y += inc;
    }
    lut[1024] = 32767;
  }

  // x,y: undistorted, normalized coordinates
  // xd,yd: distorted, normalized coordinates
  void distort(double x, double y, double& xd, double& yd) const
  {
    double x2 = x * x;
    double y2 = y * y;
    double r2 = x2 + y2;
    double xy = x * y;
    double kr = ((k3 * r2 + k2) * r2 + k1) * r2 + 1.0;
    xd = x * kr + p2 * (r2 + 2 * x2) + 2 * p1 * xy;
    yd = y * kr + p1 * (r2 + 2 * y2) + 2 * p2 * xy;
  }

  // The inverse of distort() using Newton's method
  // Return true if converged correctly
  // This function considers tangential distortion with double precision.
  bool undistort(double x, double y, double& xu, double& yu) const
  {
    double x0 = x;
    double y0 = y;

    double last_x = x;
    double last_y = y;
    const int max_iterations = 100;
    int iter;
    for (iter = 0; iter < max_iterations; iter++)
    {
      double x2 = x * x;
      double y2 = y * y;
      double x2y2 = x2 + y2;
      double x2y22 = x2y2 * x2y2;
      double x2y23 = x2y2 * x2y22;

      // Jacobian matrix
      double Ja = k3 * x2y23 + (k2 + 6 * k3 * x2) * x2y22 + (k1 + 4 * k2 * x2) * x2y2 +
                  2 * k1 * x2 + 6 * p2 * x + 2 * p1 * y + 1;
      double Jb =
          6 * k3 * x * y * x2y22 + 4 * k2 * x * y * x2y2 + 2 * k1 * x * y + 2 * p1 * x + 2 * p2 * y;
      double Jc = Jb;
      double Jd = k3 * x2y23 + (k2 + 6 * k3 * y2) * x2y22 + (k1 + 4 * k2 * y2) * x2y2 +
                  2 * k1 * y2 + 2 * p2 * x + 6 * p1 * y + 1;

      // Inverse Jacobian
      double Jdet = 1 / (Ja * Jd - Jb * Jc);
      double a = Jd * Jdet;
      double b = -Jb * Jdet;
      double c = -Jc * Jdet;
      double d = Ja * Jdet;

      double f, g;
      distort(x, y, f, g);
      f -= x0;
      g -= y0;

      x -= a * f + b * g;
      y -= c * f + d * g;
      const double eps = std::numeric_limits<double>::epsilon() * 16;
      if (fabs(x - last_x) <= eps && fabs(y - last_y) <= eps)
        break;
      last_x = x;
      last_y = y;
    }
    xu = x;
    yu = y;
    return iter < max_iterations;
  }
};

class RuntimeStatisticsRecorder
{
public:
  virtual ~RuntimeStatisticsRecorder() {}
  virtual void recordFrame(Frame::Type type, const Frame& frame) = 0;
};

class RuntimeStatisticsFrameListener : public FrameListener
{
public:
  explicit RuntimeStatisticsFrameListener(RuntimeStatisticsRecorder* recorder)
      : recorder_(recorder), target_(0)
  {
  }

  void setTarget(FrameListener* target) { target_.store(target, std::memory_order_release); }

  virtual bool onNewFrame(Frame::Type type, Frame* frame)
  {
    if (frame != 0)
      recorder_->recordFrame(type, *frame);
    FrameListener* target = target_.load(std::memory_order_acquire);
    return target != 0 && target->onNewFrame(type, frame);
  }

private:
  RuntimeStatisticsRecorder* recorder_;
  std::atomic<FrameListener*> target_;
};

void updateRuntimeFrameStatistics(DeviceRuntimeStatistics& statistics, bool has_last_sequence[3],
                                  Frame::Type type, const Frame& frame)
{
  size_t index = 0;
  StreamRuntimeStatistics* stream = 0;
  switch (type)
  {
  case Frame::Color:
    index = 0;
    stream = &statistics.color;
    break;
  case Frame::Ir:
    index = 1;
    stream = &statistics.ir;
    break;
  case Frame::Depth:
    index = 2;
    stream = &statistics.depth;
    break;
  default:
    return;
  }

  if (has_last_sequence[index])
  {
    const int32_t skipped = static_cast<int32_t>(frame.sequence - (stream->last_sequence + 1u));
    if (skipped > 0)
      stream->sequence_gaps += static_cast<uint32_t>(skipped);
  }
  has_last_sequence[index] = true;
  ++stream->decoded_frames;
  if (frame.status != 0)
    ++stream->status_error_frames;
  stream->last_sequence = frame.sequence;
  stream->last_device_timestamp = frame.timestamp;
  stream->last_arrival_timestamp_us = frame.arrival_timestamp_us;
}

/** Freenect2 device implementation. */
class Freenect2DeviceImpl : public Freenect2Device,
                            private TransferPoolEventListener,
                            private RuntimeStatisticsRecorder
{
private:
  mutable libfreenect2::mutex state_mutex_;
  DeviceState state_;
  std::string last_error_;
  CalibrationData calibration_data_;
  bool calibration_ready_;
  bool has_usb_interfaces_;

  Freenect2Impl* context_;
  libusb_device* usb_device_;
  libusb_device_handle* usb_device_handle_;

  BulkTransferPool rgb_transfer_pool_;
  IsoTransferPool ir_transfer_pool_;

  UsbControl usb_control_;
  CommandTransaction command_tx_;
  int command_seq_;

  const PacketPipeline* pipeline_;
  std::string serial_, firmware_;
  Freenect2Device::IrCameraParams ir_camera_params_;
  Freenect2Device::ColorCameraParams rgb_camera_params_;
  mutable libfreenect2::mutex statistics_mutex_;
  DeviceRuntimeStatistics statistics_;
  bool has_last_sequence_[3];
  RuntimeStatisticsFrameListener color_statistics_listener_;
  RuntimeStatisticsFrameListener depth_statistics_listener_;
  void rollbackStreamStart();
  void setOperationalState(DeviceState state, const std::string& error = std::string());
  virtual void recordFrame(Frame::Type type, const Frame& frame);
  virtual void onTransferPoolEvent(TransferPoolEventListener::Event event, unsigned char endpoint);

public:
  Freenect2DeviceImpl(Freenect2Impl* context, const PacketPipeline* pipeline,
                      libusb_device* usb_device, libusb_device_handle* usb_device_handle,
                      const std::string& serial);
  virtual ~Freenect2DeviceImpl();

  bool isSameUsbDevice(libusb_device* other);

  virtual std::string getSerialNumber();
  virtual std::string getFirmwareVersion();
  virtual std::string getPacketPipelineName();
  virtual DeviceState getState() const;
  virtual std::string getLastError() const;
  virtual DeviceRuntimeStatistics getRuntimeStatistics() const;
  virtual bool getCalibrationData(CalibrationData& calibration) const;

  virtual Freenect2Device::ColorCameraParams getColorCameraParams();
  virtual Freenect2Device::IrCameraParams getIrCameraParams();
  virtual void setColorCameraParams(const Freenect2Device::ColorCameraParams& params);
  virtual void setIrCameraParams(const Freenect2Device::IrCameraParams& params);
  virtual void setConfiguration(const Freenect2Device::Config& config);

  int nextCommandSeq();

  bool open();

  virtual void setColorFrameListener(libfreenect2::FrameListener* rgb_frame_listener);
  virtual void setIrAndDepthFrameListener(libfreenect2::FrameListener* ir_frame_listener);
  virtual void setColorAutoExposure(float exposure_compensation = 0);
  virtual void setColorSemiAutoExposure(float pseudo_exposure_time_ms);
  virtual void setColorManualExposure(float integration_time_ms, float analog_gain);
  virtual void setColorSetting(ColorSettingCommandType cmd, uint32_t value);
  virtual void setColorSetting(ColorSettingCommandType cmd, float value);
  virtual uint32_t getColorSetting(ColorSettingCommandType cmd);
  virtual float getColorSettingFloat(ColorSettingCommandType cmd);
  virtual void setLedStatus(LedSettings led);
  virtual bool start();
  virtual bool startStreams(bool rgb, bool depth);
  virtual bool stop();
  virtual bool close();
};

class Freenect2ReplayDevice : public Freenect2Device, private RuntimeStatisticsRecorder
{
public:
  Freenect2ReplayDevice(Freenect2ReplayImpl* context_,
                        const std::vector<std::string>& frame_filenames,
                        const PacketPipeline* pipeline,
                        const Freenect2Replay::Calibration* calibration);
  Freenect2ReplayDevice(Freenect2ReplayImpl* context_, const recording::RecordingData& recording,
                        const PacketPipeline* pipeline, const ReplayOptions& options);
  virtual ~Freenect2ReplayDevice();

  virtual std::string getSerialNumber();
  virtual std::string getFirmwareVersion();
  virtual std::string getPacketPipelineName();
  virtual DeviceState getState() const;
  virtual std::string getLastError() const;
  virtual DeviceRuntimeStatistics getRuntimeStatistics() const;
  virtual bool getCalibrationData(CalibrationData& calibration) const;
  virtual bool getCalibrationProfile(CalibrationProfile& profile) const;

  virtual ColorCameraParams getColorCameraParams();
  virtual IrCameraParams getIrCameraParams();
  virtual void setColorCameraParams(const ColorCameraParams& params);
  virtual void setIrCameraParams(const IrCameraParams& params);
  virtual void setConfiguration(const Config& config);

  virtual void setColorFrameListener(FrameListener* listener);
  virtual void setIrAndDepthFrameListener(FrameListener* listener);

  virtual void setColorAutoExposure(float) {}
  virtual void setColorSemiAutoExposure(float) {}
  virtual void setColorManualExposure(float, float) {}
  virtual void setColorSetting(ColorSettingCommandType, uint32_t) {}
  virtual void setColorSetting(ColorSettingCommandType, float) {}
  virtual uint32_t getColorSetting(ColorSettingCommandType) { return 0u; }
  virtual float getColorSettingFloat(ColorSettingCommandType) { return 0.0f; }
  virtual void setLedStatus(LedSettings) {}

  bool open();

  virtual bool start();
  virtual bool startStreams(bool rgb, bool depth);
  virtual bool stop();
  virtual bool close();

  // X, Z, LUT tables are generated in setIrCameraParams().
  void loadP0Tables(unsigned char* buffer, size_t buffer_length);

private:
  bool processRawFrame(Frame::Type type, Frame* frame);
  void processRgbFrame(Frame* frame);
  void processDepthFrame(Frame* frame);

  void run();
  void runRecording();
  bool waitForRecordedOffset(uint64_t replay_start_us, uint64_t offset_us);
  void stopWorkerLocked();
  static void static_execute(void* arg);

  Freenect2ReplayImpl* context_;
  const PacketPipeline* pipeline_;
  size_t buffer_size_;
  DepthPacket packet_;

  std::vector<std::string> frame_filenames_;
  libfreenect2::thread* t_;
  // Serializes startStreams()/stop()/close() so concurrent callers cannot
  // create, join, or delete t_ during another lifecycle transition. Never
  // taken by the worker thread itself.
  libfreenect2::mutex thread_mutex_;
  std::atomic<bool> running_;
  libfreenect2::mutex timing_mutex_;
  libfreenect2::condition_variable timing_condition_;
  mutable libfreenect2::mutex state_mutex_;
  DeviceState state_;
  std::string last_error_;
  bool enable_rgb_;
  bool enable_depth_;
  bool has_calibration_;
  Freenect2Replay::Calibration calibration_;
  bool recording_mode_;
  ReplayOptions replay_options_;
  recording::RecordingData recording_;
  std::string serial_;
  std::string firmware_;

  Freenect2Device::IrCameraParams ir_camera_params_;
  Freenect2Device::ColorCameraParams rgb_camera_params_;
  mutable libfreenect2::mutex statistics_mutex_;
  DeviceRuntimeStatistics statistics_;
  bool has_last_sequence_[3];
  RuntimeStatisticsFrameListener color_statistics_listener_;
  RuntimeStatisticsFrameListener depth_statistics_listener_;
  virtual void recordFrame(Frame::Type type, const Frame& frame);
};

struct PrintBusAndDevice
{
  libusb_device* dev_;
  int status_;

  PrintBusAndDevice(libusb_device* dev, int status = 0) : dev_(dev), status_(status) {}
};

std::ostream& operator<<(std::ostream& out, const PrintBusAndDevice& dev)
{
  out << "@" << int(libusb_get_bus_number(dev.dev_)) << ":"
      << int(libusb_get_device_address(dev.dev_));
  if (dev.status_)
    out << " " << usb::formatLibusbError(dev.status_);
  return out;
}

/** Freenect2 device storage and control. */
class Freenect2Impl
{
private:
  bool managed_usb_context_;
  libusb_context* usb_context_;
  EventLoop usb_event_loop_;

public:
  struct UsbDeviceWithSerial
  {
    libusb_device* dev;
    std::string serial;
  };
  typedef std::vector<UsbDeviceWithSerial> UsbDeviceVector;
  typedef std::vector<Freenect2DeviceImpl*> DeviceVector;

  bool has_device_enumeration_;
  UsbDeviceVector enumerated_devices_;
  DeviceVector devices_;

  bool initialized;

  Freenect2Impl(void* usb_context)
      : managed_usb_context_(usb_context == 0),
        usb_context_(reinterpret_cast<libusb_context*>(usb_context)),
        has_device_enumeration_(false), initialized(false)
  {
#ifdef __linux__
    if (libusb_get_version()->nano < 10952)
    {
      LOG_ERROR << "Your libusb does not support large iso buffer!";
      return;
    }
#endif

    if (managed_usb_context_)
    {
      int r = libusb_init(&usb_context_);
      if (r != 0)
      {
        LOG_ERROR << "failed to create usb context: " << usb::formatLibusbError(r);
        return;
      }

#if defined(_WIN32) || defined(__WIN32__) || defined(__WINDOWS__)
      (void)libusb_set_option(usb_context_, LIBUSB_OPTION_USE_USBDK);
#endif
    }

    usb_event_loop_.start(usb_context_);
    initialized = true;
  }

  ~Freenect2Impl()
  {
    if (!initialized)
      return;

    clearDevices();
    clearDeviceEnumeration();

    usb_event_loop_.stop();

    if (managed_usb_context_ && usb_context_ != 0)
    {
      libusb_exit(usb_context_);
      usb_context_ = 0;
    }
  }

  void addDevice(Freenect2DeviceImpl* device)
  {
    if (!initialized)
      return;

    devices_.push_back(device);
  }

  void removeDevice(Freenect2DeviceImpl* device)
  {
    if (!initialized)
      return;

    DeviceVector::iterator it = std::find(devices_.begin(), devices_.end(), device);

    if (it != devices_.end())
    {
      devices_.erase(it);
    }
    else
    {
      LOG_WARNING << "tried to remove device, which is not in the internal device list!";
    }
  }

  bool tryGetDevice(libusb_device* usb_device, Freenect2DeviceImpl** device)
  {
    if (!initialized)
      return false;

    for (DeviceVector::iterator it = devices_.begin(); it != devices_.end(); ++it)
    {
      if ((*it)->isSameUsbDevice(usb_device))
      {
        *device = *it;
        return true;
      }
    }

    return false;
  }

  void clearDevices()
  {
    if (!initialized)
      return;

    DeviceVector devices(devices_.begin(), devices_.end());

    for (DeviceVector::iterator it = devices.begin(); it != devices.end(); ++it)
    {
      delete (*it);
    }

    if (!devices_.empty())
    {
      LOG_WARNING << "after deleting all devices the internal device list should be empty!";
    }
  }

  void clearDeviceEnumeration()
  {
    if (!initialized)
      return;

    // free enumerated device pointers, this should not affect opened devices
    for (UsbDeviceVector::iterator it = enumerated_devices_.begin();
         it != enumerated_devices_.end(); ++it)
    {
      libusb_unref_device(it->dev);
    }

    enumerated_devices_.clear();
    has_device_enumeration_ = false;
  }

  void enumerateDevices()
  {
    if (!initialized)
      return;

    LOG_INFO << "enumerating devices...";
    libusb_device** device_list;
    int num_devices = libusb_get_device_list(usb_context_, &device_list);

    LOG_INFO << num_devices << " usb devices connected";

    if (num_devices > 0)
    {
      for (int idx = 0; idx < num_devices; ++idx)
      {
        libusb_device* dev = device_list[idx];
        libusb_device_descriptor dev_desc;

        libusb_get_device_descriptor(dev, &dev_desc); // this is always successful

        if (dev_desc.idVendor == Freenect2Device::VendorId &&
            (dev_desc.idProduct == Freenect2Device::ProductId ||
             dev_desc.idProduct == Freenect2Device::ProductIdPreview))
        {
          Freenect2DeviceImpl* freenect2_dev;

          // prevent error if device is already open
          if (tryGetDevice(dev, &freenect2_dev))
          {
            UsbDeviceWithSerial dev_with_serial;
            dev_with_serial.dev = dev;
            dev_with_serial.serial = freenect2_dev->getSerialNumber();

            enumerated_devices_.push_back(dev_with_serial);
            continue;
          }
          else
          {
            libusb_device_handle* dev_handle;
            int r = libusb_open(dev, &dev_handle);

            if (r == LIBUSB_SUCCESS)
            {
              unsigned char buffer[1024];
              r = libusb_get_string_descriptor_ascii(dev_handle, dev_desc.iSerialNumber, buffer,
                                                     sizeof(buffer));
              libusb_close(dev_handle);

              if (r > LIBUSB_SUCCESS)
              {
                UsbDeviceWithSerial dev_with_serial;
                dev_with_serial.dev = dev;
                dev_with_serial.serial = std::string(reinterpret_cast<char*>(buffer), size_t(r));

                LOG_INFO << "found valid Kinect v2 " << PrintBusAndDevice(dev) << " with serial "
                         << dev_with_serial.serial;
                // valid Kinect v2
                // The device list reference is transferred to enumerated_devices_
                // and released in clearDeviceEnumeration().
                enumerated_devices_.push_back(dev_with_serial);
                continue;
              }
              else
              {
                LOG_ERROR << "failed to get serial number of Kinect v2: "
                          << PrintBusAndDevice(dev, r);
              }
            }
            else
            {
              LOG_ERROR << "failed to open Kinect v2: " << PrintBusAndDevice(dev, r);
            }
          }
        }
        libusb_unref_device(dev);
      }
    }

    libusb_free_device_list(device_list, 0);
    has_device_enumeration_ = true;

    LOG_INFO << "found " << enumerated_devices_.size() << " devices";
  }

  int getNumDevices()
  {
    if (!initialized)
      return 0;

    if (!has_device_enumeration_)
    {
      enumerateDevices();
    }
    return enumerated_devices_.size();
  }

  Freenect2Device* openDevice(int idx, const PacketPipeline* factory, bool attempting_reset);
};

class Freenect2ReplayImpl
{
private:
  typedef std::vector<Freenect2ReplayDevice*> DeviceVector;
  DeviceVector devices_;

public:
  ~Freenect2ReplayImpl() { clearDevices(); }

  void addDevice(Freenect2ReplayDevice* device) { devices_.push_back(device); }

  void removeDevice(Freenect2ReplayDevice* device)
  {
    DeviceVector::iterator it = std::find(devices_.begin(), devices_.end(), device);

    if (it != devices_.end())
    {
      devices_.erase(it);
    }
    else
    {
      LOG_WARNING << "tried to remove a REPLAY device, which is not in the internal device list!";
    }
  }

  void clearDevices()
  {
    DeviceVector devices(devices_.begin(), devices_.end());

    for (DeviceVector::iterator it = devices.begin(); it != devices.end(); ++it)
    {
      delete (*it);
    }

    // Should never happen
    if (!devices_.empty())
    {
      LOG_WARNING << "after deleting all REPLAY devices the internal device list should be empty!";
    }
  }

  Freenect2Device* openDevice(const std::vector<std::string>& frame_filenames,
                              const PacketPipeline* pipeline,
                              const Freenect2Replay::Calibration* calibration = NULL);
  Freenect2Device* openRecording(const recording::RecordingData& recording,
                                 const PacketPipeline* pipeline, const ReplayOptions& options);
};

Freenect2Device::~Freenect2Device() {}

ReplayOptions::ReplayOptions() : salvage_incomplete(false), reproduce_timing(false) {}

bool Freenect2Device::getCalibrationData(CalibrationData&) const
{
  return false;
}

bool Freenect2Device::getCalibrationProfile(CalibrationProfile&) const
{
  return false;
}

DeviceRuntimeStatistics Freenect2Device::getRuntimeStatistics() const
{
  return DeviceRuntimeStatistics();
}

Freenect2DeviceImpl::Freenect2DeviceImpl(Freenect2Impl* context, const PacketPipeline* pipeline,
                                         libusb_device* usb_device,
                                         libusb_device_handle* usb_device_handle,
                                         const std::string& serial)
    : state_(DeviceCreated), calibration_ready_(false), has_usb_interfaces_(false),
      context_(context), usb_device_(usb_device), usb_device_handle_(usb_device_handle),
      rgb_transfer_pool_(usb_device_handle, 0x83), ir_transfer_pool_(usb_device_handle, 0x84),
      usb_control_(usb_device_handle_), command_tx_(usb_device_handle_, 0x81, 0x02),
      command_seq_(0), pipeline_(pipeline), serial_(serial), firmware_("<unknown>"),
      ir_camera_params_(), rgb_camera_params_(), has_last_sequence_{false, false, false},
      color_statistics_listener_(this), depth_statistics_listener_(this)
{
  rgb_transfer_pool_.setCallback(pipeline_->getRgbPacketParser());
  ir_transfer_pool_.setCallback(pipeline_->getIrPacketParser());
  rgb_transfer_pool_.setEventListener(this);
  ir_transfer_pool_.setEventListener(this);
}

Freenect2DeviceImpl::~Freenect2DeviceImpl()
{
  if (getState() != DeviceClosed)
    close();
  context_->removeDevice(this);

  delete pipeline_;
}

int Freenect2DeviceImpl::nextCommandSeq()
{
  return command_seq_++;
}

void Freenect2DeviceImpl::onTransferPoolEvent(TransferPoolEventListener::Event event,
                                              unsigned char endpoint)
{
  std::ostringstream message;
  if (event == TransferPoolEventListener::UsbDeviceDisconnected)
    message << "USB device disconnected on endpoint 0x" << std::hex << int(endpoint);
  else
    message << "terminal USB transfer stall on endpoint 0x" << std::hex << int(endpoint);

  {
    libfreenect2::lock_guard statistics_guard(statistics_mutex_);
    if (event == TransferPoolEventListener::UsbDeviceDisconnected)
      ++statistics_.disconnect_events;
    else
      ++statistics_.transfer_stall_events;
  }
  {
    libfreenect2::lock_guard guard(state_mutex_);
    if (state_ == DeviceClosed)
      return;
    if (event == TransferPoolEventListener::UsbDeviceDisconnected)
      state_ = DeviceDisconnected;
    else if (state_ != DeviceDisconnected)
      state_ = DeviceError;
    else
      return;
    last_error_ = message.str();
  }
  LOG_ERROR << "device " << serial_ << ": " << message.str();
}

void Freenect2DeviceImpl::setOperationalState(DeviceState state, const std::string& error)
{
  libfreenect2::lock_guard guard(state_mutex_);
  if (state_ == DeviceDisconnected || state_ == DeviceError || state_ == DeviceClosed)
    return;
  state_ = state;
  last_error_ = error;
}

bool Freenect2DeviceImpl::isSameUsbDevice(libusb_device* other)
{
  libusb_device* self = 0;
  {
    libfreenect2::lock_guard guard(state_mutex_);
    if (state_ != DeviceClosed && state_ != DeviceDisconnected && state_ != DeviceError &&
        usb_device_ != 0)
      self = libusb_ref_device(usb_device_);
  }

  if (self == 0 || other == 0)
    return false;

  const unsigned char bus = libusb_get_bus_number(self);
  const unsigned char address = libusb_get_device_address(self);
  const unsigned char other_bus = libusb_get_bus_number(other);
  const unsigned char other_address = libusb_get_device_address(other);

  libusb_unref_device(self);
  return bus == other_bus && address == other_address;
}

std::string Freenect2DeviceImpl::getSerialNumber()
{
  return serial_;
}

std::string Freenect2DeviceImpl::getFirmwareVersion()
{
  return firmware_;
}

std::string Freenect2DeviceImpl::getPacketPipelineName()
{
  return pipeline_ == NULL ? std::string() : pipeline_->getName();
}

DeviceState Freenect2DeviceImpl::getState() const
{
  libfreenect2::lock_guard guard(state_mutex_);
  return state_;
}

std::string Freenect2DeviceImpl::getLastError() const
{
  libfreenect2::lock_guard guard(state_mutex_);
  return last_error_;
}

DeviceRuntimeStatistics Freenect2DeviceImpl::getRuntimeStatistics() const
{
  libfreenect2::lock_guard guard(statistics_mutex_);
  return statistics_;
}

void Freenect2DeviceImpl::recordFrame(Frame::Type type, const Frame& frame)
{
  libfreenect2::lock_guard guard(statistics_mutex_);
  updateRuntimeFrameStatistics(statistics_, has_last_sequence_, type, frame);
}

bool Freenect2DeviceImpl::getCalibrationData(CalibrationData& calibration) const
{
  libfreenect2::lock_guard guard(state_mutex_);
  if (!calibration_ready_)
    return false;
  calibration = calibration_data_;
  return true;
}

Freenect2Device::ColorCameraParams Freenect2DeviceImpl::getColorCameraParams()
{
  return rgb_camera_params_;
}

Freenect2Device::IrCameraParams Freenect2DeviceImpl::getIrCameraParams()
{
  return ir_camera_params_;
}

void Freenect2DeviceImpl::setColorCameraParams(const Freenect2Device::ColorCameraParams& params)
{
  rgb_camera_params_ = params;
}

void Freenect2DeviceImpl::setIrCameraParams(const Freenect2Device::IrCameraParams& params)
{
  ir_camera_params_ = params;
  DepthPacketProcessor* proc = pipeline_->getDepthPacketProcessor();
  if (proc != 0)
  {
    IrCameraTables tables(params);
    proc->loadXZTables(&tables.xtable[0], &tables.ztable[0]);
    proc->loadLookupTable(&tables.lut[0]);
  }
}

Freenect2Device::Config::Config()
    : MinDepth(0.5f),
      MaxDepth(4.5f), // set to > 8000 for best performance when using the kde pipeline
      EnableBilateralFilter(true), EnableEdgeAwareFilter(true)
{
}

void Freenect2DeviceImpl::setConfiguration(const Freenect2Device::Config& config)
{
  DepthPacketProcessor* proc = pipeline_->getDepthPacketProcessor();
  if (proc != 0)
    proc->setConfiguration(config);
}

void Freenect2DeviceImpl::setColorFrameListener(libfreenect2::FrameListener* rgb_frame_listener)
{
  // TODO: should only be possible, if not started
  color_statistics_listener_.setTarget(rgb_frame_listener);
  // A null listener must reach the processor as null so it can skip decode
  // work entirely, rather than decoding into the statistics interposer.
  if (pipeline_->getRgbPacketProcessor() != 0)
    pipeline_->getRgbPacketProcessor()->setFrameListener(
        rgb_frame_listener != 0 ? &color_statistics_listener_ : 0);
}

void Freenect2DeviceImpl::setIrAndDepthFrameListener(libfreenect2::FrameListener* ir_frame_listener)
{
  // TODO: should only be possible, if not started
  depth_statistics_listener_.setTarget(ir_frame_listener);
  if (pipeline_->getDepthPacketProcessor() != 0)
    pipeline_->getDepthPacketProcessor()->setFrameListener(
        ir_frame_listener != 0 ? &depth_statistics_listener_ : 0);
}

void Freenect2DeviceImpl::setColorAutoExposure(float exposure_compensation)
{
  CommandTransaction::Result result;
  command_tx_.execute(ColorSettingCommand(COLOR_SETTING_SET_ACS, 0u), result);
  command_tx_.execute(ColorSettingCommand(COLOR_SETTING_SET_EXPOSURE_MODE, 0u),
                      result); // 0 == Fully auto
  command_tx_.execute(
      ColorSettingCommand(COLOR_SETTING_SET_EXPOSURE_COMPENSATION, exposure_compensation), result);
}

void Freenect2DeviceImpl::setColorSemiAutoExposure(float pseudo_exposure_time_ms)
{
  CommandTransaction::Result result;
  command_tx_.execute(ColorSettingCommand(COLOR_SETTING_SET_ACS, 0u), result);
  command_tx_.execute(ColorSettingCommand(COLOR_SETTING_SET_EXPOSURE_MODE, 3u),
                      result); // 3 == Semi-auto
  command_tx_.execute(
      ColorSettingCommand(COLOR_SETTING_SET_EXPOSURE_TIME_MS, pseudo_exposure_time_ms), result);
}

void Freenect2DeviceImpl::setColorManualExposure(float integration_time_ms, float analog_gain)
{
  CommandTransaction::Result result;
  command_tx_.execute(ColorSettingCommand(COLOR_SETTING_SET_ACS, 0u), result);
  command_tx_.execute(ColorSettingCommand(COLOR_SETTING_SET_EXPOSURE_MODE, 4u),
                      result); // 4 == Fully manual
  command_tx_.execute(ColorSettingCommand(COLOR_SETTING_SET_INTEGRATION_TIME, integration_time_ms),
                      result);
  command_tx_.execute(ColorSettingCommand(COLOR_SETTING_SET_ANALOG_GAIN, analog_gain), result);
}

void Freenect2DeviceImpl::setColorSetting(ColorSettingCommandType cmd, uint32_t value)
{
  CommandTransaction::Result result;
  command_tx_.execute(ColorSettingCommand(cmd, value), result);
}

void Freenect2DeviceImpl::setColorSetting(ColorSettingCommandType cmd, float value)
{
  CommandTransaction::Result result;
  command_tx_.execute(ColorSettingCommand(cmd, value), result);
}

uint32_t Freenect2DeviceImpl::getColorSetting(ColorSettingCommandType cmd)
{
  CommandTransaction::Result result;
  command_tx_.execute(ColorSettingCommand(cmd), result);
  if (result.size() < sizeof(ColorSettingResponse))
  {
    LOG_WARNING << "failed to get color setting, response size " << result.size()
                << " too small, expected " << sizeof(ColorSettingResponse);
    return 0u;
  }
  ColorSettingResponse const* data = reinterpret_cast<ColorSettingResponse const*>(&result[0]);
  return data->Data;
}

float Freenect2DeviceImpl::getColorSettingFloat(ColorSettingCommandType cmd)
{
  uint32_t data = getColorSetting(cmd);
  float out;
  memcpy(&out, &data, sizeof(out));
  return out;
}

void Freenect2DeviceImpl::setLedStatus(LedSettings led)
{
  CommandTransaction::Result result;
  command_tx_.execute(LedSettingCommand(led), result);
}

bool Freenect2DeviceImpl::open()
{
  LOG_INFO << "opening...";

  if (getState() != DeviceCreated)
    return false;

  if (usb_control_.setConfiguration() != UsbControl::Success)
    return false;
  if (!has_usb_interfaces_ && usb_control_.claimInterfaces() != UsbControl::Success)
    return false;
  has_usb_interfaces_ = true;

  if (usb_control_.setIsochronousDelay() != UsbControl::Success)
    return false;
  // TODO: always fails right now with error 6 - TRANSFER_OVERFLOW!
  // if(usb_control_.setPowerStateLatencies() != UsbControl::Success) return false;
  if (usb_control_.setIrInterfaceState(UsbControl::Disabled) != UsbControl::Success)
    return false;
  if (usb_control_.enablePowerStates() != UsbControl::Success)
    return false;
  if (usb_control_.setVideoTransferFunctionState(UsbControl::Disabled) != UsbControl::Success)
    return false;

  int max_iso_packet_size;
  if (usb_control_.getIrMaxIsoPacketSize(max_iso_packet_size) != UsbControl::Success)
    return false;

  if (max_iso_packet_size < 0x8400)
  {
    LOG_ERROR << "max iso packet size for endpoint 0x84 too small! (expected: " << 0x8400
              << " got: " << max_iso_packet_size << ")";
    return false;
  }

  unsigned rgb_xfer_size = 0x4000;
  unsigned rgb_num_xfers = 20;
  unsigned ir_pkts_per_xfer = 8;
  unsigned ir_num_xfers = 60;

#if defined(__APPLE__)
  ir_pkts_per_xfer = 128;
  ir_num_xfers = 4;
#elif defined(_WIN32) || defined(__WIN32__) || defined(__WINDOWS__)
  // For multi-Kinect setup, there is a 64 fd limit on poll().
  rgb_xfer_size = 1048576;
  rgb_num_xfers = 3;
  ir_pkts_per_xfer = 64;
  ir_num_xfers = 8;
#endif

  overrideUnsignedFromEnvironment("LIBFREENECT2_RGB_TRANSFER_SIZE", &rgb_xfer_size);
  overrideUnsignedFromEnvironment("LIBFREENECT2_RGB_TRANSFERS", &rgb_num_xfers);
  overrideUnsignedFromEnvironment("LIBFREENECT2_IR_PACKETS", &ir_pkts_per_xfer);
  overrideUnsignedFromEnvironment("LIBFREENECT2_IR_TRANSFERS", &ir_num_xfers);

  LOG_INFO << "transfer pool sizes"
           << " rgb: " << rgb_num_xfers << "*" << rgb_xfer_size << " ir: " << ir_num_xfers << "*"
           << ir_pkts_per_xfer << "*" << max_iso_packet_size;
  rgb_transfer_pool_.allocate(rgb_num_xfers, rgb_xfer_size);
  ir_transfer_pool_.allocate(ir_num_xfers, ir_pkts_per_xfer, max_iso_packet_size);

  setOperationalState(DeviceOpen);

  LOG_INFO << "opened";

  return true;
}

bool Freenect2DeviceImpl::start()
{
  return startStreams(true, true);
}

void Freenect2DeviceImpl::rollbackStreamStart()
{
  if (rgb_transfer_pool_.enabled())
  {
    rgb_transfer_pool_.disableSubmission();
    rgb_transfer_pool_.cancel();
  }
  if (ir_transfer_pool_.enabled())
  {
    ir_transfer_pool_.disableSubmission();
    ir_transfer_pool_.cancel();
  }

  usb_control_.setIrInterfaceState(UsbControl::Disabled);
  CommandTransaction::Result result;
  command_tx_.execute(StopCommand(nextCommandSeq()), result);
  command_tx_.execute(SetStreamDisabledCommand(nextCommandSeq()), result);
  usb_control_.setVideoTransferFunctionState(UsbControl::Disabled);
  setOperationalState(DeviceOpen, "stream start failed and was rolled back");
}

bool Freenect2DeviceImpl::startStreams(bool enable_rgb, bool enable_depth)
{
  LOG_INFO << "starting...";
  {
    libfreenect2::lock_guard guard(statistics_mutex_);
    ++statistics_.start_attempts;
  }
  if (getState() != DeviceOpen)
    return false;

  CommandTransaction::Result serial_result, firmware_result, result;
  std::vector<unsigned char> p0_tables;

  if (usb_control_.setVideoTransferFunctionState(UsbControl::Enabled) != UsbControl::Success)
  {
    rollbackStreamStart();
    return false;
  }

  if (!command_tx_.execute(ReadFirmwareVersionsCommand(nextCommandSeq()), firmware_result))
  {
    rollbackStreamStart();
    return false;
  }
  firmware_ = FirmwareVersionResponse(firmware_result).toString();

  if (!command_tx_.execute(ReadHardwareInfoCommand(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }
  // The hardware version is currently useless.  It is only used to select the
  // IR normalization table, but we don't have that.

  if (!command_tx_.execute(ReadSerialNumberCommand(nextCommandSeq()), serial_result))
  {
    rollbackStreamStart();
    return false;
  }
  std::string new_serial = SerialNumberResponse(serial_result).toString();

  if (serial_ != new_serial)
  {
    LOG_WARNING << "serial number reported by libusb " << serial_ << " differs from serial number "
                << new_serial << " in device protocol! ";
  }

  if (!command_tx_.execute(ReadDepthCameraParametersCommand(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }
  setIrCameraParams(DepthCameraParamsResponse(result).toIrCameraParams());

  if (!command_tx_.execute(ReadP0TablesCommand(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }
  p0_tables.assign(result.begin(), result.end());
  if (pipeline_->getDepthPacketProcessor() != 0)
    pipeline_->getDepthPacketProcessor()->loadP0TablesFromCommandResponse(result.data(),
                                                                          result.size());

  if (!command_tx_.execute(ReadRgbCameraParametersCommand(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }
  setColorCameraParams(RgbCameraParamsResponse(result).toColorCameraParams());

  if (!command_tx_.execute(SetModeEnabledWith0x00640064Command(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }
  if (!command_tx_.execute(SetModeDisabledCommand(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }

  int timeout = 50; // about 5 seconds (100ms x 50)
  for (uint32_t status = 0, last = 0; (status & 1) == 0 && 0 < timeout; last = status, timeout--)
  {
    if (!command_tx_.execute(ReadStatus0x090000Command(nextCommandSeq()), result))
    {
      rollbackStreamStart();
      return false;
    }
    status = Status0x090000Response(result).toNumber();
    if (status != last)
      LOG_DEBUG << "status 0x090000: " << status;
    if ((status & 1) == 0)
      this_thread::sleep_for(chrono::milliseconds(100));
  }
  if (timeout == 0)
  {
    LOG_DEBUG << "status 0x090000: timeout";
  }

  if (!command_tx_.execute(InitStreamsCommand(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }

  if (usb_control_.setIrInterfaceState(UsbControl::Enabled) != UsbControl::Success)
  {
    rollbackStreamStart();
    return false;
  }

  if (!command_tx_.execute(ReadStatus0x090000Command(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }
  LOG_DEBUG << "status 0x090000: " << Status0x090000Response(result).toNumber();

  if (!command_tx_.execute(SetStreamEnabledCommand(nextCommandSeq()), result))
  {
    rollbackStreamStart();
    return false;
  }

  // command_tx_.execute(Unknown0x47Command(nextCommandSeq()), result);
  // command_tx_.execute(Unknown0x46Command(nextCommandSeq()), result);
  /*
    command_tx_.execute(SetModeEnabledCommand(nextCommandSeq()), result);
    command_tx_.execute(SetModeDisabledCommand(nextCommandSeq()), result);

    usb_control_.setIrInterfaceState(UsbControl::Enabled);

    command_tx_.execute(SetModeEnabledWith0x00640064Command(nextCommandSeq()), result);
    command_tx_.execute(ReadData0x26Command(nextCommandSeq()), result);
    command_tx_.execute(ReadStatus0x100007Command(nextCommandSeq()), result);
    command_tx_.execute(SetModeEnabledWith0x00500050Command(nextCommandSeq()), result);
    command_tx_.execute(ReadData0x26Command(nextCommandSeq()), result);
    command_tx_.execute(ReadStatus0x100007Command(nextCommandSeq()), result);
    command_tx_.execute(ReadData0x26Command(nextCommandSeq()), result);
    command_tx_.execute(ReadData0x26Command(nextCommandSeq()), result);
  */
  if (enable_rgb)
  {
    LOG_INFO << "submitting rgb transfers...";
    rgb_transfer_pool_.enableSubmission();
    if (!rgb_transfer_pool_.submit())
    {
      rollbackStreamStart();
      return false;
    }
  }

  if (enable_depth)
  {
    LOG_INFO << "submitting depth transfers...";
    ir_transfer_pool_.enableSubmission();
    if (!ir_transfer_pool_.submit())
    {
      rollbackStreamStart();
      return false;
    }
  }

  setOperationalState(DeviceStreaming);
  bool initialized = false;
  {
    libfreenect2::lock_guard guard(state_mutex_);
    if (state_ == DeviceStreaming)
    {
      calibration_data_.color = rgb_camera_params_;
      calibration_data_.ir = ir_camera_params_;
      calibration_data_.p0_tables.swap(p0_tables);
      calibration_ready_ = true;
      initialized = true;
    }
  }
  if (!initialized)
  {
    rollbackStreamStart();
    return false;
  }
  {
    libfreenect2::lock_guard guard(statistics_mutex_);
    ++statistics_.successful_starts;
  }
  LOG_INFO << "started";
  return true;
}

bool Freenect2DeviceImpl::stop()
{
  LOG_INFO << "stopping...";
  {
    libfreenect2::lock_guard guard(statistics_mutex_);
    ++statistics_.stop_calls;
  }

  const DeviceState initial_state = getState();
  if (initial_state != DeviceStreaming && initial_state != DeviceDisconnected &&
      initial_state != DeviceError)
  {
    LOG_INFO << "already stopped, doing nothing";
    return true;
  }

  bool success = true;

  if (rgb_transfer_pool_.enabled())
  {
    LOG_INFO << "canceling rgb transfers...";
    rgb_transfer_pool_.disableSubmission();
    rgb_transfer_pool_.cancel();
  }

  if (ir_transfer_pool_.enabled())
  {
    LOG_INFO << "canceling depth transfers...";
    ir_transfer_pool_.disableSubmission();
    ir_transfer_pool_.cancel();
  }

  if (usb_control_.setIrInterfaceState(UsbControl::Disabled) != UsbControl::Success)
    success = false;

  CommandTransaction::Result result;
  if (!command_tx_.execute(SetModeEnabledWith0x00640064Command(nextCommandSeq()), result))
    success = false;
  if (!command_tx_.execute(SetModeDisabledCommand(nextCommandSeq()), result))
    success = false;
  if (!command_tx_.execute(StopCommand(nextCommandSeq()), result))
    success = false;
  if (!command_tx_.execute(SetStreamDisabledCommand(nextCommandSeq()), result))
    success = false;
  if (!command_tx_.execute(SetModeEnabledCommand(nextCommandSeq()), result))
    success = false;
  if (!command_tx_.execute(SetModeDisabledCommand(nextCommandSeq()), result))
    success = false;
  if (!command_tx_.execute(SetModeEnabledCommand(nextCommandSeq()), result))
    success = false;
  if (!command_tx_.execute(SetModeDisabledCommand(nextCommandSeq()), result))
    success = false;

  if (usb_control_.setVideoTransferFunctionState(UsbControl::Disabled) != UsbControl::Success)
    success = false;

  setOperationalState(DeviceOpen,
                      success ? std::string() : "device stopped with control-transfer errors");
  LOG_INFO << (success ? "stopped" : "stopped with control-transfer errors");
  return success;
}

bool Freenect2DeviceImpl::close()
{
  LOG_INFO << "closing...";

  const DeviceState initial_state = getState();
  if (initial_state == DeviceClosed)
  {
    LOG_INFO << "already closed, doing nothing";
    return true;
  }

  bool success = true;
  if ((initial_state == DeviceStreaming || initial_state == DeviceDisconnected ||
       initial_state == DeviceError) &&
      !stop())
    success = false;

  CommandTransaction::Result result;
  if (!command_tx_.execute(SetModeEnabledWith0x00640064Command(nextCommandSeq()), result))
    success = false;
  if (!command_tx_.execute(SetModeDisabledCommand(nextCommandSeq()), result))
    success = false;
  /* This command actually reboots the device and makes it disappear for 3 seconds.
   * Protonect can restart instantly without it.
   */
#ifdef __APPLE__
  /* Kinect will disappear on Mac OS X regardless during close().
   * Painstaking effort could not determine the root cause.
   * See https://github.com/OpenKinect/libfreenect2/issues/539
   *
   * Shut down Kinect explicitly on Mac and wait a fixed time.
   */
  const bool shutdown_sent = command_tx_.execute(ShutdownCommand(nextCommandSeq()), result);
  if (!shutdown_sent)
    success = false;
  libfreenect2::this_thread::sleep_for(libfreenect2::chrono::milliseconds(4 * 1000));
#endif

  if (pipeline_->getRgbPacketProcessor() != 0)
    pipeline_->getRgbPacketProcessor()->setFrameListener(0);

  if (pipeline_->getDepthPacketProcessor() != 0)
    pipeline_->getDepthPacketProcessor()->setFrameListener(0);

  if (has_usb_interfaces_)
  {
#ifdef __APPLE__
    if (shutdown_sent)
    {
      LOG_INFO << "skipping interface release after macOS shutdown; libusb_close will release the handle";
    }
    else
#endif
    {
      LOG_INFO << "releasing usb interfaces...";

      if (usb_control_.releaseInterfaces() != UsbControl::Success)
        success = false;
    }
    has_usb_interfaces_ = false;
  }

  LOG_INFO << "deallocating usb transfer pools...";
  rgb_transfer_pool_.deallocate();
  ir_transfer_pool_.deallocate();

  LOG_INFO << "closing usb device...";

  if (usb_device_handle_ != 0)
    libusb_close(usb_device_handle_);
  {
    // Publish the terminal state and clear the USB pointers atomically with
    // respect to isSameUsbDevice().
    libfreenect2::lock_guard guard(state_mutex_);
    usb_device_handle_ = 0;
    usb_device_ = 0;
    if (!success && state_ != DeviceDisconnected && state_ != DeviceError)
      last_error_ = "device closed with shutdown errors";
    state_ = DeviceClosed;
  }
  LOG_INFO << (success ? "closed" : "closed with shutdown errors");
  return success;
}

PacketPipeline* createPacketPipeline(const std::string& name, int device_id)
{
  return createPacketPipeline(name, PacketPipelineConfig(), device_id);
}

PacketPipeline* createPacketPipeline(const std::string& name, const PacketPipelineConfig& config,
                                     int device_id)
{
  (void)device_id;
#if defined(LIBFREENECT2_WITH_OPENGL_SUPPORT)
  if (name == "opengl")
    return new OpenGLPacketPipeline(config);
#endif
#if defined(LIBFREENECT2_WITH_CUDA_SUPPORT)
  if (name == "cuda")
    return new CudaPacketPipeline(config, device_id);
  if (name == "cuda_kde")
    return new CudaKdePacketPipeline(config, device_id);
#endif
#if defined(LIBFREENECT2_WITH_OPENCL_SUPPORT)
  if (name == "opencl")
    return new OpenCLPacketPipeline(config, device_id);
  if (name == "opencl_kde")
    return new OpenCLKdePacketPipeline(config, device_id);
#endif
#if defined(LIBFREENECT2_WITH_METAL_SUPPORT)
  if (name == "metal")
    return new MetalPacketPipeline(config, device_id);
#endif
  if (name == "cpu")
    return new CpuPacketPipeline(config);
  if (name == "dump")
    return new DumpPacketPipeline();
  return NULL;
}

std::vector<std::string> getCompiledPacketPipelines()
{
  std::vector<std::string> names;
  names.push_back("cpu");
  names.push_back("dump");
#if defined(LIBFREENECT2_WITH_METAL_SUPPORT)
  names.push_back("metal");
#endif
#if defined(LIBFREENECT2_WITH_OPENGL_SUPPORT)
  names.push_back("opengl");
#endif
#if defined(LIBFREENECT2_WITH_OPENCL_SUPPORT)
  names.push_back("opencl");
  names.push_back("opencl_kde");
#endif
#if defined(LIBFREENECT2_WITH_CUDA_SUPPORT)
  names.push_back("cuda");
  names.push_back("cuda_kde");
#endif
  return names;
}

std::vector<std::string> getAvailablePacketPipelines()
{
  const std::vector<std::string> compiled = getCompiledPacketPipelines();
  std::vector<std::string> available;
  for (std::vector<std::string>::const_iterator it = compiled.begin(); it != compiled.end(); ++it)
  {
    PacketPipeline* pipeline = createPacketPipeline(*it);
    if (pipeline != NULL && pipeline->good())
      available.push_back(*it);
    delete pipeline;
  }
  return available;
}

#if defined(LIBFREENECT2_WITH_METAL_SUPPORT) || defined(LIBFREENECT2_WITH_OPENGL_SUPPORT) ||       \
    defined(LIBFREENECT2_WITH_CUDA_SUPPORT) || defined(LIBFREENECT2_WITH_OPENCL_SUPPORT)
/** Return the pipeline if its depth processor has a usable device at runtime;
 *  otherwise delete it, warn, and return NULL so the caller can fall back.
 *  A GPU backend can be compiled in yet unavailable at runtime (no device on
 *  VM guests / headless CI), and constructing the next pipeline in the chain
 *  must not depend on the previous one succeeding. */
static PacketPipeline* acceptIfDepthProcessorGood(PacketPipeline* pipeline, const char* name)
{
  DepthPacketProcessor* dpp = pipeline->getDepthPacketProcessor();
  if (dpp && dpp->good())
    return pipeline;
  LOG_WARNING << name
              << " depth processing is unavailable on this machine; trying the next pipeline.";
  delete pipeline;
  return NULL;
}
#endif

PacketPipeline* createDefaultPacketPipeline()
{
  return createDefaultPacketPipeline(PacketPipelineConfig());
}

PacketPipeline* createDefaultPacketPipeline(const PacketPipelineConfig& config)
{
  const char* pipeline_env = std::getenv("LIBFREENECT2_PIPELINE");
  if (pipeline_env)
  {
    std::string requested(pipeline_env);
    if (requested == "gl")
      requested = "opengl";
    else if (requested == "cl")
      requested = "opencl";
    PacketPipeline* pipeline = createPacketPipeline(requested, config);
    if (pipeline != NULL && pipeline->good())
      return pipeline;
    delete pipeline;
    LOG_WARNING << "`" << pipeline_env << "' pipeline is not available.";
  }

  // Prefer GPU pipelines in order, but probe each for a usable runtime device
  // and fall through to the next when it has none. The CPU pipeline is always
  // available and terminates the chain, so a machine with no usable GPU keeps
  // producing depth instead of dropping every packet (or aborting the process
  // inside a pipeline constructor).
#if defined(LIBFREENECT2_WITH_METAL_SUPPORT) || defined(LIBFREENECT2_WITH_OPENGL_SUPPORT) ||       \
    defined(LIBFREENECT2_WITH_CUDA_SUPPORT) || defined(LIBFREENECT2_WITH_OPENCL_SUPPORT)
  PacketPipeline* pipeline = NULL;
#endif
#if defined(LIBFREENECT2_WITH_METAL_SUPPORT)
  // Metal is the native GPU API on Apple platforms, where OpenGL is deprecated.
  if ((pipeline = acceptIfDepthProcessorGood(new MetalPacketPipeline(config), "Metal")))
    return pipeline;
#endif
#if defined(LIBFREENECT2_WITH_OPENGL_SUPPORT)
  if ((pipeline = acceptIfDepthProcessorGood(new OpenGLPacketPipeline(config), "OpenGL")))
    return pipeline;
#endif
#if defined(LIBFREENECT2_WITH_CUDA_SUPPORT)
  if ((pipeline = acceptIfDepthProcessorGood(new CudaPacketPipeline(config), "CUDA")))
    return pipeline;
#endif
#if defined(LIBFREENECT2_WITH_OPENCL_SUPPORT)
  if ((pipeline = acceptIfDepthProcessorGood(new OpenCLPacketPipeline(config), "OpenCL")))
    return pipeline;
#endif
  return new CpuPacketPipeline(config);
}

Freenect2::Freenect2(void* usb_context) : impl_(new Freenect2Impl(usb_context)) {}

Freenect2::~Freenect2()
{
  delete impl_;
}

int Freenect2::enumerateDevices()
{
  impl_->clearDeviceEnumeration();
  return impl_->getNumDevices();
}

std::string Freenect2::getDeviceSerialNumber(int idx)
{
  if (!impl_->initialized)
    return std::string();
  if (idx >= impl_->getNumDevices() || idx < 0)
    return std::string();

  return impl_->enumerated_devices_.at(static_cast<size_t>(idx)).serial;
}

std::string Freenect2::getDefaultDeviceSerialNumber()
{
  return getDeviceSerialNumber(0);
}

bool Freenect2::waitForDevice(const std::string& serial, uint32_t timeout_ms, uint32_t poll_ms)
{
  if (serial.empty())
    return false;

  const uint64_t start_us = monotonicTimeMicroseconds();
  const uint64_t timeout_us = static_cast<uint64_t>(timeout_ms) * 1000;
  const uint64_t poll_us = static_cast<uint64_t>(poll_ms == 0 ? 1 : poll_ms) * 1000;
  for (;;)
  {
    const int device_count = enumerateDevices();
    for (int index = 0; index < device_count; ++index)
    {
      if (getDeviceSerialNumber(index) == serial)
        return true;
    }

    const uint64_t elapsed_us = monotonicTimeMicroseconds() - start_us;
    if (elapsed_us >= timeout_us)
      return false;

    const uint64_t remaining_us = timeout_us - elapsed_us;
    const uint64_t delay_us = std::min(poll_us, remaining_us);
    libfreenect2::this_thread::sleep_for(libfreenect2::chrono::microseconds(delay_us));
  }
}

Freenect2Device* Freenect2::openDevice(int idx)
{
  return openDevice(idx, createDefaultPacketPipeline());
}

Freenect2Device* Freenect2::openDevice(int idx, const PacketPipeline* pipeline)
{
  return impl_->openDevice(idx, pipeline, true);
}

Freenect2Device* Freenect2Impl::openDevice(int idx, const PacketPipeline* pipeline,
                                           bool attempting_reset)
{
  int num_devices = getNumDevices();
  Freenect2DeviceImpl* device = 0;

  if (idx < 0 || idx >= num_devices)
  {
    LOG_ERROR << "requested device " << idx << " is not connected!";
    delete pipeline;

    return device;
  }

  Freenect2Impl::UsbDeviceWithSerial& dev = enumerated_devices_.at(static_cast<size_t>(idx));
  libusb_device_handle* dev_handle;

  if (tryGetDevice(dev.dev, &device))
  {
    LOG_WARNING << "device " << PrintBusAndDevice(dev.dev) << " is already be open!";
    delete pipeline;

    return device;
  }

  const int usb_speed = libusb_get_device_speed(dev.dev);
  if (usb::isKnownSubSuperSpeed(usb_speed))
  {
    LOG_ERROR << "Kinect v2 " << PrintBusAndDevice(dev.dev) << " negotiated "
              << usb::formatLibusbSpeed(usb_speed)
              << ", but SuperSpeed USB 3 is required. Connect the sensor directly with a "
                 "known-good USB 3 cable and port.";
    delete pipeline;
    return device;
  }
  if (!usb::isSuperSpeedOrHigher(usb_speed))
  {
    LOG_WARNING << "libusb could not report the negotiated speed for Kinect v2 "
                << PrintBusAndDevice(dev.dev)
                << "; continuing because the USB backend may not "
                   "support speed reporting.";
  }

  int r;
  for (int i = 0; i < 10; i++)
  {
    r = libusb_open(dev.dev, &dev_handle);
    if (r == LIBUSB_SUCCESS)
    {
      break;
    }
    LOG_INFO << "device unavailable right now, retrying";
    this_thread::sleep_for(chrono::milliseconds(100));
  }

  if (r != LIBUSB_SUCCESS)
  {
    LOG_ERROR << "failed to open Kinect v2: " << PrintBusAndDevice(dev.dev, r);
    delete pipeline;

    return device;
  }

  if (attempting_reset)
  {
    r = libusb_reset_device(dev_handle);

    if (r == LIBUSB_ERROR_NOT_FOUND)
    {
      // From libusb documentation:
      // "If the reset fails, the descriptors change, or the previous state
      // cannot be restored, the device will appear to be disconnected and
      // reconnected. This means that the device handle is no longer valid (you
      // should close it) and rediscover the device. A return code of
      // LIBUSB_ERROR_NOT_FOUND indicates when this is the case."

      // be a good citizen
      libusb_close(dev_handle);

      // HACK: wait for the planets to align... (When the reset fails it may
      // take a short while for the device to show up on the bus again. In the
      // absence of hotplug support, we just wait a little. If this code path
      // is followed there will already be a delay opening the device fully so
      // adding a little more is tolerable.)
      libfreenect2::this_thread::sleep_for(libfreenect2::chrono::milliseconds(1000));

      // reenumerate devices
      LOG_INFO << "re-enumerating devices after reset";
      clearDeviceEnumeration();
      enumerateDevices();

      // re-open without reset
      return openDevice(idx, pipeline, false);
    }
    else if (r != LIBUSB_SUCCESS)
    {
      LOG_ERROR << "failed to reset Kinect v2: " << PrintBusAndDevice(dev.dev, r);
      delete pipeline;

      return device;
    }
  }

  device = new Freenect2DeviceImpl(this, pipeline, dev.dev, dev_handle, dev.serial);
  addDevice(device);

  if (!device->open())
  {
    delete device;
    device = 0;

    LOG_ERROR << "failed to open Kinect v2: " << PrintBusAndDevice(dev.dev);
  }

  return device;
}

Freenect2Device* Freenect2::openDevice(const std::string& serial)
{
  return openDevice(serial, createDefaultPacketPipeline());
}

Freenect2Device* Freenect2::openDevice(const std::string& serial, const PacketPipeline* pipeline)
{
  Freenect2Device* device = 0;
  int num_devices = impl_->getNumDevices();

  for (int idx = 0; idx < num_devices; ++idx)
  {
    if (impl_->enumerated_devices_.at(static_cast<size_t>(idx)).serial == serial)
    {
      return openDevice(idx, pipeline);
    }
  }

  delete pipeline;
  return device;
}

Freenect2Device* Freenect2::openDefaultDevice()
{
  return openDevice(0);
}

Freenect2Device* Freenect2::openDefaultDevice(const PacketPipeline* pipeline)
{
  return openDevice(0, pipeline);
}

Freenect2ReplayDevice::Freenect2ReplayDevice(Freenect2ReplayImpl* context,
                                             const std::vector<std::string>& frame_filenames,
                                             const PacketPipeline* pipeline,
                                             const Freenect2Replay::Calibration* calibration)
    : context_(context), pipeline_(pipeline), frame_filenames_(frame_filenames), t_(NULL),
      running_(false), state_(DeviceCreated), enable_rgb_(true), enable_depth_(true),
      has_calibration_(calibration != NULL), recording_mode_(false), serial_(LIBFREENECT2_VERSION),
      firmware_(LIBFREENECT2_VERSION), ir_camera_params_(), rgb_camera_params_(),
      has_last_sequence_{false, false, false}, color_statistics_listener_(this),
      depth_statistics_listener_(this)
{
  if (calibration != NULL)
    calibration_ = *calibration;
  size_t single_image = 512 * 424 * 11 / 8;
  buffer_size_ = 10 * single_image;
  if (pipeline_ != NULL && pipeline_->getDepthPacketProcessor() != NULL)
    pipeline_->getDepthPacketProcessor()->allocateBuffer(packet_, buffer_size_);
}

Freenect2ReplayDevice::Freenect2ReplayDevice(Freenect2ReplayImpl* context,
                                             const recording::RecordingData& recording,
                                             const PacketPipeline* pipeline,
                                             const ReplayOptions& options)
    : context_(context), pipeline_(pipeline), t_(NULL), running_(false), state_(DeviceCreated),
      enable_rgb_(true), enable_depth_(true), has_calibration_(true), recording_mode_(true),
      replay_options_(options), recording_(recording), serial_(recording.manifest.serial),
      firmware_(recording.manifest.firmware), ir_camera_params_(), rgb_camera_params_(),
      has_last_sequence_{false, false, false}, color_statistics_listener_(this),
      depth_statistics_listener_(this)
{
  calibration_.color = recording.calibration.color;
  calibration_.ir = recording.calibration.ir;
  calibration_.p0_tables = recording.calibration.p0_tables;
  IrCameraTables tables(calibration_.ir);
  calibration_.x_table.assign(tables.xtable.begin(), tables.xtable.end());
  calibration_.z_table.assign(tables.ztable.begin(), tables.ztable.end());
  calibration_.lookup_table.assign(tables.lut.begin(), tables.lut.end());

  size_t single_image = 512 * 424 * 11 / 8;
  buffer_size_ = 10 * single_image;
  if (pipeline_ != NULL && pipeline_->getDepthPacketProcessor() != NULL)
    pipeline_->getDepthPacketProcessor()->allocateBuffer(packet_, buffer_size_);
}

Freenect2ReplayDevice::~Freenect2ReplayDevice()
{
  close();
  context_->removeDevice(this);
  delete pipeline_;
}

std::string Freenect2ReplayDevice::getSerialNumber()
{
  return serial_;
}

std::string Freenect2ReplayDevice::getFirmwareVersion()
{
  return firmware_;
}

std::string Freenect2ReplayDevice::getPacketPipelineName()
{
  return pipeline_ == NULL ? std::string() : pipeline_->getName();
}

DeviceState Freenect2ReplayDevice::getState() const
{
  libfreenect2::lock_guard guard(state_mutex_);
  return state_;
}

std::string Freenect2ReplayDevice::getLastError() const
{
  libfreenect2::lock_guard guard(state_mutex_);
  return last_error_;
}

DeviceRuntimeStatistics Freenect2ReplayDevice::getRuntimeStatistics() const
{
  libfreenect2::lock_guard guard(statistics_mutex_);
  return statistics_;
}

void Freenect2ReplayDevice::recordFrame(Frame::Type type, const Frame& frame)
{
  libfreenect2::lock_guard guard(statistics_mutex_);
  updateRuntimeFrameStatistics(statistics_, has_last_sequence_, type, frame);
}

bool Freenect2ReplayDevice::getCalibrationData(CalibrationData& calibration) const
{
  libfreenect2::lock_guard guard(state_mutex_);
  if (!has_calibration_ || state_ == DeviceCreated || state_ == DeviceError)
    return false;
  calibration.color = calibration_.color;
  calibration.ir = calibration_.ir;
  calibration.p0_tables = calibration_.p0_tables;
  return true;
}

bool Freenect2ReplayDevice::getCalibrationProfile(CalibrationProfile& profile) const
{
  libfreenect2::lock_guard guard(state_mutex_);
  if (!recording_mode_ || !recording_.has_profile || state_ == DeviceCreated ||
      state_ == DeviceError)
    return false;
  profile = recording_.profile;
  return true;
}

Freenect2Device::ColorCameraParams Freenect2ReplayDevice::getColorCameraParams()
{
  return rgb_camera_params_;
}

Freenect2Device::IrCameraParams Freenect2ReplayDevice::getIrCameraParams()
{
  return ir_camera_params_;
}

void Freenect2ReplayDevice::setColorCameraParams(const Freenect2Device::ColorCameraParams& params)
{
  rgb_camera_params_ = params;
}

void Freenect2ReplayDevice::setIrCameraParams(const Freenect2Device::IrCameraParams& params)
{
  ir_camera_params_ = params;
  DepthPacketProcessor* proc = pipeline_->getDepthPacketProcessor();
  if (proc != 0)
  {
    IrCameraTables tables(params);
    proc->loadXZTables(&tables.xtable[0], &tables.ztable[0]);
    proc->loadLookupTable(&tables.lut[0]);
  }
}

void Freenect2ReplayDevice::setConfiguration(const Freenect2Device::Config& config)
{
  DepthPacketProcessor* proc = pipeline_->getDepthPacketProcessor();
  if (proc != 0)
    proc->setConfiguration(config);
}

void Freenect2ReplayDevice::setColorFrameListener(FrameListener* listener)
{
  color_statistics_listener_.setTarget(listener);
  // Keep the processor's null-listener decode skip: interpose statistics only
  // while a real consumer is attached.
  RgbPacketProcessor* proc = pipeline_->getRgbPacketProcessor();
  if (proc != NULL)
  {
    proc->setFrameListener(listener != NULL ? &color_statistics_listener_ : NULL);
  }
}

void Freenect2ReplayDevice::setIrAndDepthFrameListener(FrameListener* listener)
{
  depth_statistics_listener_.setTarget(listener);
  DepthPacketProcessor* proc = pipeline_->getDepthPacketProcessor();
  if (proc != NULL)
  {
    proc->setFrameListener(listener != NULL ? &depth_statistics_listener_ : NULL);
  }
}

bool Freenect2ReplayDevice::open()
{
  LOG_INFO << "opening...";

  const auto fail = [this](const std::string& error)
  {
    libfreenect2::lock_guard guard(state_mutex_);
    state_ = DeviceError;
    last_error_ = error;
    return false;
  };

  if (pipeline_ == NULL || (!recording_mode_ && frame_filenames_.empty()))
    return fail("replay requires a pipeline and at least one frame");

  if (has_calibration_)
  {
    DepthPacketProcessor* proc = pipeline_->getDepthPacketProcessor();
    if (calibration_.p0_tables.size() < sizeof(protocol::P0TablesResponse))
    {
      LOG_ERROR << "truncated replay P0 table response: " << calibration_.p0_tables.size();
      return fail("truncated replay P0 table response");
    }
    if (calibration_.x_table.size() != DepthPacketProcessor::TABLE_SIZE ||
        calibration_.z_table.size() != DepthPacketProcessor::TABLE_SIZE)
    {
      LOG_ERROR << "invalid replay X/Z table length";
      return fail("invalid replay X/Z table length");
    }
    if (calibration_.lookup_table.size() != DepthPacketProcessor::LUT_SIZE)
    {
      LOG_ERROR << "invalid replay lookup table length: " << calibration_.lookup_table.size();
      return fail("invalid replay lookup table length");
    }

    setColorCameraParams(calibration_.color);
    setIrCameraParams(calibration_.ir);
    if (proc != NULL)
    {
      proc->loadP0TablesFromCommandResponse(&calibration_.p0_tables[0],
                                            calibration_.p0_tables.size());
      proc->loadXZTables(&calibration_.x_table[0], &calibration_.z_table[0]);
      proc->loadLookupTable(&calibration_.lookup_table[0]);
    }
  }

  {
    libfreenect2::lock_guard guard(state_mutex_);
    state_ = DeviceOpen;
    last_error_.clear();
  }
  return true;
}

bool Freenect2ReplayDevice::close()
{
  libfreenect2::lock_guard thread_guard(thread_mutex_);
  LOG_INFO << "closing...";

  {
    libfreenect2::lock_guard guard(state_mutex_);
    if (state_ == DeviceClosed)
    {
      LOG_INFO << "already closed, doing nothing";
      return true;
    }
  }

  stopWorkerLocked();

  if (pipeline_ != NULL && pipeline_->getRgbPacketProcessor() != 0)
    pipeline_->getRgbPacketProcessor()->setFrameListener(0);

  if (pipeline_ != NULL && pipeline_->getDepthPacketProcessor() != 0)
    pipeline_->getDepthPacketProcessor()->setFrameListener(0);

  {
    libfreenect2::lock_guard guard(state_mutex_);
    state_ = DeviceClosed;
  }
  LOG_INFO << "closed";
  return true;
}

bool Freenect2ReplayDevice::processRawFrame(Frame::Type type, Frame* frame)
{
  if (frame->format != Frame::Raw)
  {
    return false;
  }
  switch (type)
  {
  case Frame::Color:
    processRgbFrame(frame);
    break;
  case Frame::Depth:
    processDepthFrame(frame);
    break;
  default:
    return false;
  }
  return true;
}

void Freenect2ReplayDevice::processRgbFrame(Frame* frame)
{
  RgbPacket packet;

  packet.timestamp = frame->timestamp;
  packet.arrival_timestamp_us = monotonicTimeMicroseconds();
  packet.sequence = frame->sequence;
  packet.jpeg_buffer = frame->data;
  packet.jpeg_buffer_length = frame->bytes_per_pixel;
  packet.exposure = frame->exposure;
  packet.gain = frame->gain;
  packet.gamma = frame->gamma;

  pipeline_->getRgbPacketProcessor()->process(packet);
}

void Freenect2ReplayDevice::processDepthFrame(Frame* frame)
{
  DepthPacket packet;

  packet.timestamp = frame->timestamp;
  packet.arrival_timestamp_us = monotonicTimeMicroseconds();
  packet.sequence = frame->sequence;
  packet.buffer = frame->data;
  packet.buffer_length = frame->bytes_per_pixel;

  pipeline_->getDepthPacketProcessor()->process(packet);
}

void Freenect2ReplayDevice::loadP0Tables(unsigned char* buffer, size_t buffer_length)
{
  pipeline_->getDepthPacketProcessor()->loadP0TablesFromCommandResponse(buffer, buffer_length);
}

void Freenect2ReplayDevice::static_execute(void* arg)
{
  static_cast<Freenect2ReplayDevice*>(arg)->run();
}

bool Freenect2ReplayDevice::start()
{
  return startStreams(true, true);
}

bool Freenect2ReplayDevice::startStreams(bool enable_rgb, bool enable_depth)
{
  libfreenect2::lock_guard thread_guard(thread_mutex_);
  LOG_INFO << "Freenect2ReplayDevice: starting: rgb: " << enable_rgb << ", depth: " << enable_depth;
  {
    libfreenect2::lock_guard guard(statistics_mutex_);
    ++statistics_.start_attempts;
  }
  {
    libfreenect2::lock_guard guard(state_mutex_);
    if (state_ != DeviceOpen || running_.load() || (!enable_rgb && !enable_depth))
    {
      last_error_ = state_ == DeviceClosed ? "replay device is closed"
                                           : "replay is already running or no stream was selected";
      return false;
    }
    state_ = DeviceStreaming;
    last_error_.clear();
  }
  if (t_ != NULL)
  {
    t_->join();
    delete t_;
    t_ = NULL;
  }
  enable_rgb_ = enable_rgb;
  enable_depth_ = enable_depth;
  running_.store(true);
  t_ = new libfreenect2::thread(static_execute, this);
  {
    libfreenect2::lock_guard guard(statistics_mutex_);
    ++statistics_.successful_starts;
  }
  LOG_INFO << "replay started";
  return true;
}

bool Freenect2ReplayDevice::stop()
{
  libfreenect2::lock_guard thread_guard(thread_mutex_);
  {
    libfreenect2::lock_guard guard(statistics_mutex_);
    ++statistics_.stop_calls;
  }
  stopWorkerLocked();
  return true;
}

void Freenect2ReplayDevice::stopWorkerLocked()
{
  {
    libfreenect2::lock_guard guard(timing_mutex_);
    running_.store(false);
  }
  timing_condition_.notify_all();
  if (t_ != NULL)
  {
    t_->join();
    delete t_;
    t_ = NULL;
  }
  {
    libfreenect2::lock_guard guard(state_mutex_);
    if (state_ == DeviceStreaming)
    {
      state_ = DeviceOpen;
      last_error_.clear();
    }
  }
  LOG_INFO << "replay stopped";
}

bool hasSuffix(const std::string& str, const std::string& suffix)
{
  if (str.length() < suffix.length())
  {
    return false;
  }
  return str.compare(str.length() - suffix.length(), suffix.length(), suffix) == 0;
}

bool parseFrameFilename(const std::string& frame_filename, size_t timestamp_sequence[2])
{
  LOG_DEBUG << "parsing: " << frame_filename;

  if (!hasSuffix(frame_filename, ".depth") && !hasSuffix(frame_filename, ".jpg") &&
      !hasSuffix(frame_filename, ".jpeg"))
  {
    LOG_ERROR << "wrong suffix in the filename; need .depth, .jpg, or .jpeg";
    return false;
  }

  const size_t path_sep = frame_filename.find_last_of("/\\");
  const size_t basename = path_sep == std::string::npos ? 0 : path_sep + 1;
  const size_t ix3 = frame_filename.find_last_of('.');
  const size_t ix2 = ix3 == std::string::npos ? std::string::npos : frame_filename.rfind('_', ix3);
  const size_t ix1 =
      ix2 == std::string::npos ? std::string::npos : frame_filename.rfind('_', ix2 - 1);

  if (ix1 == std::string::npos || ix1 < basename || ix2 == std::string::npos ||
      ix3 == std::string::npos)
  {
    LOG_ERROR << "could not find timestamp and sequence delimiters";
    return false;
  }

  std::string ts = frame_filename.substr(ix1 + 1, ix2 - ix1 - 1);
  std::string seq = frame_filename.substr(ix2 + 1, ix3 - ix2 - 1);

  LOG_DEBUG << "ts: " << ts << ", seq: " << seq;

  if (ts.size() == 0 || seq.size() == 0)
  {
    LOG_ERROR << "could not extract timestamp or sequence";
    return false;
  }

  if (!parseUnsignedDecimal(ts.c_str(), &timestamp_sequence[0]) ||
      !parseUnsignedDecimal(seq.c_str(), &timestamp_sequence[1]))
  {
    LOG_ERROR << "timestamp or sequence is not an unsigned decimal integer";
    return false;
  }

  LOG_DEBUG << "ts: " << timestamp_sequence[0] << ", seq: " << timestamp_sequence[1];

  if (timestamp_sequence[0] == 0)
  {
    LOG_WARNING << "invalid timestamp";
    return false;
  }

  return true;
}

void Freenect2ReplayDevice::run()
{
  if (recording_mode_)
  {
    runRecording();
    return;
  }

  size_t timestamp_sequence[2] = {0};

  for (size_t i = 0; i < frame_filenames_.size() && running_.load(); i++)
  {
    std::string frame = frame_filenames_[i];

    if (parseFrameFilename(frame, timestamp_sequence) == false)
    {
      LOG_ERROR << "could not parse replay frame filename " << frame << ", skipping...";
      continue;
    }

    const bool is_depth = hasSuffix(frame, ".depth");
    const bool is_color = hasSuffix(frame, ".jpg") || hasSuffix(frame, ".jpeg");
    if ((is_depth && !enable_depth_) || (is_color && !enable_rgb_))
      continue;

    std::ifstream fd(frame.c_str(), std::ios::in | std::ios::binary);
    if (!fd)
    {
      LOG_ERROR << "failed to open replay frame: " << frame << ", skipping...";
      continue;
    }

    fd.seekg(0, fd.end);
    const std::streamoff end = fd.tellg();
    fd.seekg(0, fd.beg);
    if (end <= 0)
    {
      LOG_ERROR << "empty replay frame: " << frame << ", skipping...";
      continue;
    }
    const size_t length = static_cast<size_t>(end);

    if (is_depth)
    {
      DepthPacketProcessor* processor = pipeline_->getDepthPacketProcessor();
      if (processor == NULL || packet_.memory == NULL || length != buffer_size_)
      {
        LOG_ERROR << "invalid replay depth frame length: " << length << " (expected "
                  << buffer_size_ << "); skipping...";
        continue;
      }

      fd.read(reinterpret_cast<char*>(packet_.memory->data), length);
      if (!fd || static_cast<size_t>(fd.gcount()) != length)
      {
        LOG_ERROR << "failed to read replay frame: " << frame;
        continue;
      }

      if (!processor->ready())
      {
        LOG_WARNING << "skipping replay depth packet because calibration is incomplete: " << frame;
        continue;
      }

      packet_.timestamp = timestamp_sequence[0];
      packet_.arrival_timestamp_us = monotonicTimeMicroseconds();
      packet_.sequence = timestamp_sequence[1];
      packet_.buffer = packet_.memory->data;
      packet_.buffer_length = length;
      processor->process(packet_);
      processor->releaseBuffer(packet_);
      processor->allocateBuffer(packet_, buffer_size_);
    }
    else if (is_color)
    {
      RgbPacketProcessor* processor = pipeline_->getRgbPacketProcessor();
      if (processor == NULL)
        continue;
      std::vector<unsigned char> jpeg(length);
      fd.read(reinterpret_cast<char*>(&jpeg[0]), length);
      if (!fd || static_cast<size_t>(fd.gcount()) != length)
      {
        LOG_ERROR << "failed to read replay frame: " << frame;
        continue;
      }

      RgbPacket rgb;
      rgb.timestamp = timestamp_sequence[0];
      rgb.arrival_timestamp_us = monotonicTimeMicroseconds();
      rgb.sequence = timestamp_sequence[1];
      rgb.jpeg_buffer = &jpeg[0];
      rgb.jpeg_buffer_length = length;
      rgb.exposure = 0.0f;
      rgb.gain = 0.0f;
      rgb.gamma = 0.0f;
      processor->process(rgb);
    }
  }
  running_.store(false);
  {
    libfreenect2::lock_guard guard(state_mutex_);
    if (state_ == DeviceStreaming)
      state_ = DeviceOpen;
  }
}

void Freenect2ReplayDevice::runRecording()
{
  // The journal's global indices define cross-stream order in fast replay.
  const uint64_t replay_start_us = monotonicTimeMicroseconds();
  for (std::vector<recording::JournalEntry>::const_iterator entry = recording_.entries.begin();
       entry != recording_.entries.end() && running_.load(); ++entry)
  {
    if ((entry->stream == "color" && !enable_rgb_) || (entry->stream == "depth" && !enable_depth_))
      continue;

    if (replay_options_.reproduce_timing &&
        !waitForRecordedOffset(replay_start_us, entry->arrival_offset_us))
      break;

    std::vector<unsigned char> data;
    std::string error;
    const std::string path = recording::joinPath(recording_.directory, entry->path);
    if (!recording::readFile(path, data, &error))
    {
      LOG_ERROR << error;
      continue;
    }
    if (data.size() != entry->byte_count)
    {
      LOG_ERROR << "recorded frame " << entry->path << " has " << data.size() << " bytes, expected "
                << entry->byte_count;
      continue;
    }

    if (entry->stream == "depth")
    {
      DepthPacketProcessor* processor = pipeline_->getDepthPacketProcessor();
      if (processor == NULL || packet_.memory == NULL || data.size() != buffer_size_ ||
          !processor->ready())
      {
        LOG_ERROR << "recorded depth frame cannot be decoded: " << entry->path;
        continue;
      }
      std::memcpy(packet_.memory->data, &data[0], data.size());
      packet_.timestamp = entry->device_timestamp;
      packet_.arrival_timestamp_us = monotonicTimeMicroseconds();
      packet_.sequence = entry->sequence;
      packet_.buffer = packet_.memory->data;
      packet_.buffer_length = data.size();
      processor->process(packet_);
      processor->releaseBuffer(packet_);
      processor->allocateBuffer(packet_, buffer_size_);
    }
    else
    {
      RgbPacketProcessor* processor = pipeline_->getRgbPacketProcessor();
      if (processor == NULL || data.empty())
        continue;
      RgbPacket packet;
      packet.timestamp = entry->device_timestamp;
      packet.arrival_timestamp_us = monotonicTimeMicroseconds();
      packet.sequence = entry->sequence;
      packet.jpeg_buffer = &data[0];
      packet.jpeg_buffer_length = data.size();
      packet.exposure = entry->exposure;
      packet.gain = entry->gain;
      packet.gamma = entry->gamma;
      processor->process(packet);
    }
  }
  running_.store(false);
  libfreenect2::lock_guard guard(state_mutex_);
  if (state_ == DeviceStreaming)
    state_ = DeviceOpen;
}

bool Freenect2ReplayDevice::waitForRecordedOffset(uint64_t replay_start_us, uint64_t offset_us)
{
  const uint64_t maximum = std::numeric_limits<uint64_t>::max();
  const uint64_t target =
      offset_us > maximum - replay_start_us ? maximum : replay_start_us + offset_us;
  libfreenect2::unique_lock lock(timing_mutex_);
  while (running_.load())
  {
    const uint64_t now = monotonicTimeMicroseconds();
    if (now >= target)
      return true;
    const uint64_t remaining = target - now;
    const uint64_t slice = std::min<uint64_t>(remaining, 1000000);
    timing_condition_.wait_for(lock, chrono::microseconds(slice));
  }
  return false;
}

Freenect2Replay::Freenect2Replay() : impl_(new Freenect2ReplayImpl) {}

Freenect2Replay::~Freenect2Replay()
{
  delete impl_;
}

Freenect2Device* Freenect2Replay::openRecording(const std::string& directory,
                                                const ReplayOptions& options)
{
  return openRecording(directory, createDefaultPacketPipeline(), options);
}

Freenect2Device* Freenect2Replay::openRecording(const std::string& directory,
                                                const PacketPipeline* pipeline,
                                                const ReplayOptions& options)
{
  recording::RecordingData recording;
  std::string error;
  if (!recording::loadRecordingData(directory, options.salvage_incomplete, recording, &error))
  {
    LOG_ERROR << "failed to load recording: " << error;
    delete pipeline;
    return 0;
  }
  return impl_->openRecording(recording, pipeline, options);
}

Freenect2Device* Freenect2Replay::openDevice(const std::vector<std::string>& frame_filenames)
{
  return openDevice(frame_filenames, createDefaultPacketPipeline());
}

Freenect2Device* Freenect2Replay::openDevice(const std::vector<std::string>& frame_filenames,
                                             const PacketPipeline* pipeline)
{
  return impl_->openDevice(frame_filenames, pipeline, NULL);
}

Freenect2Device* Freenect2Replay::openDevice(const std::vector<std::string>& frame_filenames,
                                             const Calibration& calibration)
{
  return impl_->openDevice(frame_filenames, createDefaultPacketPipeline(), &calibration);
}

Freenect2Device* Freenect2Replay::openDevice(const std::vector<std::string>& frame_filenames,
                                             const Calibration& calibration,
                                             const PacketPipeline* pipeline)
{
  return impl_->openDevice(frame_filenames, pipeline, &calibration);
}

Freenect2Device* Freenect2ReplayImpl::openDevice(const std::vector<std::string>& frame_filenames,
                                                 const PacketPipeline* pipeline,
                                                 const Freenect2Replay::Calibration* calibration)
{
  Freenect2ReplayDevice* device =
      new Freenect2ReplayDevice(this, frame_filenames, pipeline, calibration);
  addDevice(device);

  if (!device->open())
  {
    delete device;
    device = 0;
    LOG_ERROR << "failed to instantiate a replay device!";
  }

  return device;
}

Freenect2Device* Freenect2ReplayImpl::openRecording(const recording::RecordingData& recording,
                                                    const PacketPipeline* pipeline,
                                                    const ReplayOptions& options)
{
  Freenect2ReplayDevice* device = new Freenect2ReplayDevice(this, recording, pipeline, options);
  addDevice(device);
  if (!device->open())
  {
    delete device;
    device = 0;
    LOG_ERROR << "failed to instantiate a recording replay device!";
  }
  return device;
}

} /* namespace libfreenect2 */

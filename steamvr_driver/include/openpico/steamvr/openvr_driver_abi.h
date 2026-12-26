// SPDX-License-Identifier: Apache-2.0
#pragma once

// Clean-room OpenVR 2.x Linux (x86_64/aarch64) driver ABI definitions.
// Vtable slot ordering, enum numeric values, and POD packing match SteamVR's
// Itanium C++ ABI expectations on Linux without depending on third-party SDK headers.

#include <cstdint>
#include <cstring>

#if defined(__GNUC__) || defined(__clang__)
#define OPENPICO_STEAMVR_EXPORT __attribute__((visibility("default")))
#else
#define OPENPICO_STEAMVR_EXPORT
#endif

namespace openpico::steamvr::abi {

inline constexpr const char* kIServerTrackedDeviceProviderVersion =
    "IServerTrackedDeviceProvider_004";
inline constexpr const char* kITrackedDeviceServerDriverVersion =
    "ITrackedDeviceServerDriver_005";
inline constexpr const char* kIVRDisplayComponentVersion = "IVRDisplayComponent_002";
inline constexpr const char* kIVRDriverDirectModeComponentVersion =
    "IVRDriverDirectModeComponent_009";
inline constexpr const char* kIVRDriverInputVersion = "IVRDriverInput_003";
inline constexpr const char* kIVRPropertiesVersion = "IVRProperties_001";
inline constexpr const char* kIVRServerDriverHostVersion = "IVRServerDriverHost_006";
inline constexpr const char* kIVRDriverLogVersion = "IVRDriverLog_001";

using TrackedDeviceIndex_t = uint32_t;
using PropertyContainerHandle_t = uint64_t;
using PropertyTypeTag_t = uint32_t;
using DriverHandle_t = PropertyContainerHandle_t;
using VRInputComponentHandle_t = uint64_t;
using SharedTextureHandle_t = uint64_t;

inline constexpr TrackedDeviceIndex_t kUnTrackedDeviceIndexInvalid = 0xFFFFFFFFU;
inline constexpr PropertyContainerHandle_t kUlInvalidPropertyContainer = 0ULL;
inline constexpr VRInputComponentHandle_t kUlInvalidInputComponentHandle = 0ULL;
inline constexpr SharedTextureHandle_t kInvalidSharedTextureHandle = 0ULL;

inline constexpr PropertyTypeTag_t kUnInvalidPropertyTag = 0U;
inline constexpr PropertyTypeTag_t kUnFloatPropertyTag = 1U;
inline constexpr PropertyTypeTag_t kUnInt32PropertyTag = 2U;
inline constexpr PropertyTypeTag_t kUnUint64PropertyTag = 3U;
inline constexpr PropertyTypeTag_t kUnBoolPropertyTag = 4U;
inline constexpr PropertyTypeTag_t kUnStringPropertyTag = 5U;

enum EVREye : int32_t {
  Eye_Left = 0,
  Eye_Right = 1,
};

enum ETrackingResult : int32_t {
  TrackingResult_Uninitialized = 1,
  TrackingResult_Calibrating_InProgress = 100,
  TrackingResult_Calibrating_OutOfRange = 101,
  TrackingResult_Running_OK = 200,
  TrackingResult_Running_OutOfRange = 201,
  TrackingResult_Fallback_RotationOnly = 300,
};

enum ETrackedDeviceClass : int32_t {
  TrackedDeviceClass_Invalid = 0,
  TrackedDeviceClass_HMD = 1,
  TrackedDeviceClass_Controller = 2,
  TrackedDeviceClass_GenericTracker = 3,
  TrackedDeviceClass_TrackingReference = 4,
  TrackedDeviceClass_DisplayRedirect = 5,
};

enum ETrackedControllerRole : int32_t {
  TrackedControllerRole_Invalid = 0,
  TrackedControllerRole_LeftHand = 1,
  TrackedControllerRole_RightHand = 2,
  TrackedControllerRole_OptOut = 3,
  TrackedControllerRole_Treadmill = 4,
  TrackedControllerRole_Stylus = 5,
};

enum EVRInitError : int32_t {
  VRInitError_None = 0,
  VRInitError_Init_InterfaceNotFound = 105,
  VRInitError_Driver_Failed = 200,
  VRInitError_Driver_Unknown = 201,
  VRInitError_Driver_HmdUnknown = 202,
  VRInitError_Driver_NotLoaded = 203,
  VRInitError_Driver_RuntimeOutOfDate = 204,
  VRInitError_Driver_HmdInUse = 205,
  VRInitError_Driver_NotCalibrated = 206,
  VRInitError_Driver_CalibrationInvalid = 207,
  VRInitError_Driver_HmdDisplayNotFound = 208,
};

enum ETrackedPropertyError : int32_t {
  TrackedProp_Success = 0,
  TrackedProp_WrongDataType = 1,
  TrackedProp_WrongDeviceClass = 2,
  TrackedProp_BufferTooSmall = 3,
  TrackedProp_UnknownProperty = 4,
  TrackedProp_InvalidDevice = 5,
  TrackedProp_CouldNotContactServer = 6,
  TrackedProp_ValueNotProvidedByDevice = 7,
  TrackedProp_StringExceedsMaximumLength = 8,
  TrackedProp_NotYetAvailable = 9,
  TrackedProp_PermissionDenied = 10,
  TrackedProp_InvalidOperation = 11,
  TrackedProp_CannotWriteToWildcards = 12,
  TrackedProp_IPCReadFailure = 13,
  TrackedProp_OutOfMemory = 14,
  TrackedProp_InvalidContainer = 15,
};

enum EPropertyWriteType : int32_t {
  PropertyWrite_Set = 0,
  PropertyWrite_Erase = 1,
  PropertyWrite_SetError = 2,
};

enum ETrackedDeviceProperty : int32_t {
  Prop_Invalid = 0,
  Prop_TrackingSystemName_String = 1000,
  Prop_ModelNumber_String = 1001,
  Prop_SerialNumber_String = 1002,
  Prop_RenderModelName_String = 1003,
  Prop_ManufacturerName_String = 1005,
  Prop_TrackingFirmwareVersion_String = 1006,
  Prop_HardwareRevision_String = 1007,
  Prop_DeviceIsWireless_Bool = 1010,
  Prop_DeviceIsCharging_Bool = 1011,
  Prop_DeviceBatteryPercentage_Float = 1012,
  Prop_DeviceProvidesBatteryStatus_Bool = 1018,
  Prop_DeviceCanPowerOff_Bool = 1019,
  Prop_InputProfilePath_String = 1037,
  Prop_ControllerType_String = 1050,
  Prop_SecondsFromVsyncToPhotons_Float = 2001,
  Prop_DisplayFrequency_Float = 2002,
  Prop_UserIpdMeters_Float = 2003,
  Prop_CurrentUniverseId_Uint64 = 2004,
  Prop_IsOnDesktop_Bool = 2007,
  Prop_UserHeadToEyeDepthMeters_Float = 2026,
  Prop_DriverDirectModeSendsVsyncEvents_Bool = 2043,
  Prop_DisplaySupportsRuntimeFramerateAdjust_Bool = 2074,
  Prop_ControllerRoleHint_Int32 = 3007,
};

enum EVRInputError : int32_t {
  VRInputError_None = 0,
  VRInputError_NameNotFound = 1,
  VRInputError_WrongType = 2,
  VRInputError_InvalidHandle = 3,
  VRInputError_InvalidParam = 4,
};

enum EVRScalarType : int32_t {
  VRScalarType_Absolute = 0,
  VRScalarType_Relative = 1,
};

enum EVRScalarUnits : int32_t {
  VRScalarUnits_NormalizedOneSided = 0,
  VRScalarUnits_NormalizedTwoSided = 1,
};

enum EVRSkeletalTrackingLevel : int32_t {
  VRSkeletalTracking_Estimated = 0,
  VRSkeletalTracking_Partial = 1,
  VRSkeletalTracking_Full = 2,
};

enum EVRSkeletalMotionRange : int32_t {
  VRSkeletalMotionRange_WithController = 0,
  VRSkeletalMotionRange_WithoutController = 1,
};

enum EVREventType : uint32_t {
  VREvent_None = 0U,
  VREvent_Input_HapticVibration = 1700U,
};

#pragma pack(push, 8)

struct HmdMatrix34_t {
  float m[3][4];
};

struct HmdVector2_t {
  float v[2];
};

struct HmdVector3_t {
  float v[3];
};

struct HmdVector4_t {
  float v[4];
};

struct HmdQuaternion_t {
  double w;
  double x;
  double y;
  double z;
};

struct HmdQuaternionf_t {
  float w;
  float x;
  float y;
  float z;
};

struct HmdRect2_t {
  HmdVector2_t vTopLeft;
  HmdVector2_t vBottomRight;
};

struct VRTextureBounds_t {
  float uMin;
  float vMin;
  float uMax;
  float vMax;
};

struct DistortionCoordinates_t {
  float rfRed[2];
  float rfGreen[2];
  float rfBlue[2];
};

struct DriverPose_t {
  double poseTimeOffset;
  HmdQuaternion_t qWorldFromDriverRotation;
  double vecWorldFromDriverTranslation[3];
  HmdQuaternion_t qDriverFromHeadRotation;
  double vecDriverFromHeadTranslation[3];
  double vecPosition[3];
  double vecVelocity[3];
  double vecAcceleration[3];
  HmdQuaternion_t qRotation;
  double vecAngularVelocity[3];
  double vecAngularAcceleration[3];
  ETrackingResult result;
  bool poseIsValid;
  bool willDriftInYaw;
  bool shouldApplyHeadModel;
  bool deviceIsConnected;
};

struct TrackedDevicePose_t {
  HmdMatrix34_t mDeviceToAbsoluteTracking;
  HmdVector3_t vVelocity;
  HmdVector3_t vAngularVelocity;
  ETrackingResult eTrackingResult;
  bool bPoseIsValid;
  bool bDeviceIsConnected;
};

struct VRBoneTransform_t {
  HmdVector4_t position;
  HmdQuaternionf_t orientation;
};

struct VREvent_HapticVibration_t {
  uint64_t containerHandle;
  uint64_t componentHandle;
  float fDurationSeconds;
  float fFrequency;
  float fAmplitude;
};

union VREvent_Data_t {
  VREvent_HapticVibration_t hapticVibration;
  uint8_t reserved[64];
};

struct VREvent_t {
  uint32_t eventType;
  TrackedDeviceIndex_t trackedDeviceIndex;
  float eventAgeSeconds;
  VREvent_Data_t data;
};

struct PropertyRead_t {
  ETrackedDeviceProperty prop;
  void* pvBuffer;
  uint32_t unBufferSize;
  PropertyTypeTag_t unTag;
  uint32_t unRequiredBufferSize;
  ETrackedPropertyError eError;
};

struct PropertyWrite_t {
  ETrackedDeviceProperty prop;
  EPropertyWriteType writeType;
  ETrackedPropertyError eSetError;
  void* pvBuffer;
  uint32_t unBufferSize;
  PropertyTypeTag_t unTag;
  ETrackedPropertyError eError;
};

struct SwapTextureSetDesc_t {
  uint32_t nWidth;
  uint32_t nHeight;
  uint32_t nFormat;
  uint32_t nSampleCount;
};

struct SwapTextureSet_t {
  SharedTextureHandle_t rSharedTextureHandles[3];
  uint32_t unTextureFlags;
};

struct SubmitLayerPerEye_t {
  SharedTextureHandle_t hTexture;
  VRTextureBounds_t sBounds;
};

struct DriverDirectMode_FrameTiming {
  uint32_t m_nSize;
  uint32_t m_nNumFramePresents;
  uint32_t m_nNumMisPresented;
  uint32_t m_nNumDroppedFrames;
  uint32_t m_nReprojectionFlags;
};

struct Compositor_FrameTiming {
  uint32_t m_nSize;
  uint32_t m_nFrameIndex;
  uint32_t m_nNumFramePresents;
  uint32_t m_nNumMisPresented;
  uint32_t m_nNumDroppedFrames;
  uint32_t m_nReprojectionFlags;
  double m_flSystemTimeInSeconds;
};

#pragma pack(pop)

// -----------------------------------------------------------------------------
// OpenVR 2.x Virtual Interfaces (protected non-virtual dtor preserves slot 0!)
// -----------------------------------------------------------------------------

class IVRDriverContext {
 public:
  virtual void* GetGenericInterface(const char* pchInterfaceVersion,
                                    EVRInitError* peError = nullptr) = 0;
  virtual DriverHandle_t GetDriverHandle() = 0;

 protected:
  ~IVRDriverContext() = default;
};

class IVRDriverLog {
 public:
  virtual void Log(const char* pchLogMessage) = 0;

 protected:
  ~IVRDriverLog() = default;
};

class ITrackedDeviceServerDriver {
 public:
  virtual EVRInitError Activate(uint32_t unObjectId) = 0;
  virtual void Deactivate() = 0;
  virtual void EnterStandby() = 0;
  virtual void* GetComponent(const char* pchComponentNameAndVersion) = 0;
  virtual void DebugRequest(const char* pchRequest, char* pchResponseBuffer,
                            uint32_t unResponseBufferSize) = 0;
  virtual DriverPose_t GetPose() = 0;

 protected:
  ~ITrackedDeviceServerDriver() = default;
};

class IServerTrackedDeviceProvider {
 public:
  virtual EVRInitError Init(IVRDriverContext* pDriverContext) = 0;
  virtual void Cleanup() = 0;
  virtual const char* const* GetInterfaceVersions() = 0;
  virtual void RunFrame() = 0;
  virtual bool ShouldBlockStandbyMode() = 0;
  virtual void EnterStandby() = 0;
  virtual void LeaveStandby() = 0;

 protected:
  ~IServerTrackedDeviceProvider() = default;
};

class IVRDisplayComponent {
 public:
  virtual void GetWindowBounds(int32_t* pnX, int32_t* pnY, uint32_t* pnWidth,
                               uint32_t* pnHeight) = 0;
  virtual bool IsDisplayOnDesktop() = 0;
  virtual bool IsDisplayRealDisplay() = 0;
  virtual void GetRecommendedRenderTargetSize(uint32_t* pnWidth, uint32_t* pnHeight) = 0;
  virtual void GetEyeOutputViewport(EVREye eEye, uint32_t* pnX, uint32_t* pnY, uint32_t* pnWidth,
                                    uint32_t* pnHeight) = 0;
  virtual void GetProjectionRaw(EVREye eEye, float* pfLeft, float* pfRight, float* pfTop,
                                float* pfBottom) = 0;
  virtual DistortionCoordinates_t ComputeDistortion(EVREye eEye, float fU, float fV) = 0;
  virtual bool ComputeInverseDistortion(HmdVector2_t* pResult, EVREye eEye, uint32_t unChannel,
                                        float fU, float fV) = 0;

 protected:
  ~IVRDisplayComponent() = default;
};

class IVRDriverDirectModeComponent {
 public:
  virtual void CreateSwapTextureSet(uint32_t unPid, const SwapTextureSetDesc_t* pSwapTextureSetDesc,
                                    SwapTextureSet_t* pOutSwapTextureSet) = 0;
  virtual void DestroySwapTextureSet(SharedTextureHandle_t sharedTextureHandle) = 0;
  virtual void DestroyAllSwapTextureSets(uint32_t unPid) = 0;
  virtual void GetNextSwapTextureSetIndex(SharedTextureHandle_t sharedTextureHandles[2],
                                          uint32_t (*pIndices)[2]) = 0;
  virtual void SubmitLayer(const SubmitLayerPerEye_t (&perEye)[2]) = 0;
  virtual void Present(SharedTextureHandle_t syncTexture) = 0;
  virtual void PostPresent() = 0;
  virtual void GetFrameTiming(DriverDirectMode_FrameTiming* pFrameTiming) = 0;

 protected:
  ~IVRDriverDirectModeComponent() = default;
};

class IVRDriverInput {
 public:
  virtual EVRInputError CreateBooleanComponent(PropertyContainerHandle_t ulContainer,
                                               const char* pchName,
                                               VRInputComponentHandle_t* pHandle) = 0;
  virtual EVRInputError UpdateBooleanComponent(VRInputComponentHandle_t ulComponent, bool bNewValue,
                                               double fTimeOffset) = 0;
  virtual EVRInputError CreateScalarComponent(PropertyContainerHandle_t ulContainer,
                                              const char* pchName,
                                              VRInputComponentHandle_t* pHandle,
                                              EVRScalarType eType, EVRScalarUnits eUnits) = 0;
  virtual EVRInputError UpdateScalarComponent(VRInputComponentHandle_t ulComponent, float fNewValue,
                                              double fTimeOffset) = 0;
  virtual EVRInputError CreateHapticComponent(PropertyContainerHandle_t ulContainer,
                                              const char* pchName,
                                              VRInputComponentHandle_t* pHandle) = 0;
  virtual EVRInputError CreateSkeletonComponent(
      PropertyContainerHandle_t ulContainer, const char* pchName, const char* pchSkeletonPath,
      const char* pchBasePosePath, EVRSkeletalTrackingLevel eSkeletalTrackingLevel,
      const VRBoneTransform_t* pGripLimitTransforms, uint32_t unGripLimitTransformCount,
      VRInputComponentHandle_t* pHandle) = 0;
  virtual EVRInputError UpdateSkeletonComponent(VRInputComponentHandle_t ulComponent,
                                                EVRSkeletalMotionRange eMotionRange,
                                                const VRBoneTransform_t* pTransforms,
                                                uint32_t unTransformCount) = 0;

 protected:
  ~IVRDriverInput() = default;
};

class IVRProperties {
 public:
  virtual ETrackedPropertyError ReadPropertyBatch(PropertyContainerHandle_t ulContainerHandle,
                                                  PropertyRead_t* pBatch,
                                                  uint32_t unBatchEntryCount) = 0;
  virtual ETrackedPropertyError WritePropertyBatch(PropertyContainerHandle_t ulContainerHandle,
                                                   PropertyWrite_t* pBatch,
                                                   uint32_t unBatchEntryCount) = 0;
  virtual const char* GetPropErrorNameFromEnum(ETrackedPropertyError error) = 0;
  virtual PropertyContainerHandle_t TrackedDeviceToPropertyContainer(
      TrackedDeviceIndex_t nDevice) = 0;

 protected:
  ~IVRProperties() = default;
};

class IVRServerDriverHost {
 public:
  virtual bool TrackedDeviceAdded(const char* pchDeviceSerialNumber,
                                  ETrackedDeviceClass eDeviceClass,
                                  ITrackedDeviceServerDriver* pDriver) = 0;
  virtual void TrackedDevicePoseUpdated(uint32_t unWhichDevice, const DriverPose_t& newPose,
                                        uint32_t unPoseStructSize) = 0;
  virtual void VsyncEvent(double vsyncTimeOffsetSeconds) = 0;
  virtual void VendorSpecificEvent(uint32_t unWhichDevice, EVREventType eventType,
                                   const VREvent_Data_t& eventData, double eventTimeOffset) = 0;
  virtual bool IsExiting() = 0;
  virtual bool PollNextEvent(VREvent_t* pEvent, uint32_t uncbVREvent) = 0;
  virtual void GetRawTrackedDevicePoses(float fPredictedSecondsFromNow,
                                        TrackedDevicePose_t* pTrackedDevicePoseArray,
                                        uint32_t unTrackedDevicePoseArrayCount) = 0;
  virtual void RequestRestart(const char* pchLocalizedReason, const char* pchExecutableToStart,
                              const char* pchArguments, const char* pchWorkingDirectory) = 0;
  virtual uint32_t GetFrameTimings(Compositor_FrameTiming* pTiming, uint32_t nFrames) = 0;
  virtual void SetDisplayEyeToHead(uint32_t unWhichDevice, const HmdMatrix34_t& eyeToHeadLeft,
                                   const HmdMatrix34_t& eyeToHeadRight) = 0;
  virtual void SetDisplayProjectionRaw(uint32_t unWhichDevice, const HmdRect2_t& eyeLeft,
                                       const HmdRect2_t& eyeRight) = 0;
  virtual void SetRecommendedRenderTargetSize(uint32_t unWhichDevice, uint32_t nWidth,
                                              uint32_t nHeight) = 0;

 protected:
  ~IVRServerDriverHost() = default;
};

// Lightweight typed helper wrapping IVRProperties::WritePropertyBatch.
class PropertyHelper {
 public:
  explicit PropertyHelper(IVRProperties* props) noexcept : props_(props) {}

  ETrackedPropertyError SetString(PropertyContainerHandle_t container, ETrackedDeviceProperty prop,
                                  const char* val) const noexcept {
    if (props_ == nullptr || val == nullptr) {
      return TrackedProp_InvalidOperation;
    }
    PropertyWrite_t w{};
    w.prop = prop;
    w.writeType = PropertyWrite_Set;
    w.pvBuffer = const_cast<char*>(val);
    w.unBufferSize = static_cast<uint32_t>(std::strlen(val) + 1U);
    w.unTag = kUnStringPropertyTag;
    return props_->WritePropertyBatch(container, &w, 1U);
  }

  ETrackedPropertyError SetFloat(PropertyContainerHandle_t container, ETrackedDeviceProperty prop,
                                 float val) const noexcept {
    if (props_ == nullptr) {
      return TrackedProp_InvalidOperation;
    }
    PropertyWrite_t w{};
    w.prop = prop;
    w.writeType = PropertyWrite_Set;
    w.pvBuffer = &val;
    w.unBufferSize = static_cast<uint32_t>(sizeof(val));
    w.unTag = kUnFloatPropertyTag;
    return props_->WritePropertyBatch(container, &w, 1U);
  }

  ETrackedPropertyError SetBool(PropertyContainerHandle_t container, ETrackedDeviceProperty prop,
                                bool val) const noexcept {
    if (props_ == nullptr) {
      return TrackedProp_InvalidOperation;
    }
    PropertyWrite_t w{};
    w.prop = prop;
    w.writeType = PropertyWrite_Set;
    w.pvBuffer = &val;
    w.unBufferSize = static_cast<uint32_t>(sizeof(val));
    w.unTag = kUnBoolPropertyTag;
    return props_->WritePropertyBatch(container, &w, 1U);
  }

  ETrackedPropertyError SetInt32(PropertyContainerHandle_t container, ETrackedDeviceProperty prop,
                                 int32_t val) const noexcept {
    if (props_ == nullptr) {
      return TrackedProp_InvalidOperation;
    }
    PropertyWrite_t w{};
    w.prop = prop;
    w.writeType = PropertyWrite_Set;
    w.pvBuffer = &val;
    w.unBufferSize = static_cast<uint32_t>(sizeof(val));
    w.unTag = kUnInt32PropertyTag;
    return props_->WritePropertyBatch(container, &w, 1U);
  }

  ETrackedPropertyError SetUint64(PropertyContainerHandle_t container, ETrackedDeviceProperty prop,
                                  uint64_t val) const noexcept {
    if (props_ == nullptr) {
      return TrackedProp_InvalidOperation;
    }
    PropertyWrite_t w{};
    w.prop = prop;
    w.writeType = PropertyWrite_Set;
    w.pvBuffer = &val;
    w.unBufferSize = static_cast<uint32_t>(sizeof(val));
    w.unTag = kUnUint64PropertyTag;
    return props_->WritePropertyBatch(container, &w, 1U);
  }

 private:
  IVRProperties* props_ = nullptr;
};

}  // namespace openpico::steamvr::abi

extern "C" {
OPENPICO_STEAMVR_EXPORT void* HmdDriverFactory(const char* pInterfaceName, int* pReturnCode);
}

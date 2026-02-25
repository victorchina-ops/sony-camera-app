#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if !defined(__APPLE__)
#if defined(USE_EXPERIMENTAL_FS)
#include <experimental/filesystem>
namespace fs = std::experimental::filesystem;
#else
#include <algorithm>
#include <atomic>
#include <filesystem>

namespace fs = std::filesystem;
#endif
#endif

#if defined(__APPLE__) || defined(__linux__)
#include <unistd.h>
#endif

// macro for multibyte character
#if defined(_WIN32) || defined(_WIN64)
using CrString = std::wstring;
#define CRSTR(s) L##s
#define CrCout std::wcout
#define CrPrintf std::wprintf
#define DELIMITER CRSTR("\\")
#else
using CrString = std::string;
#define CRSTR(s) s
#define CrCout std::cout
#define CrPrintf std::printf
#define DELIMITER CRSTR("/")
#endif

#include "CameraRemote_SDK.h"
#include "CrDebugString.h"
#include "CrDeviceProperty.h"
#include "IDeviceCallback.h"

// Globals for simple state management
bool g_connected = false;
CrString g_modelId;
std::mutex g_eventPromiseMutex;
std::promise<void> *g_eventPromise = nullptr;

void setEventPromise(std::promise<void> *dp) {
  std::lock_guard<std::mutex> lock(g_eventPromiseMutex);
  g_eventPromise = dp;
}

// Globals for Transfer tracking
std::atomic<bool> g_transferFinished = false;
std::atomic<int> g_transferProgress = 0;
std::atomic<time_t> g_lastProgressTime = 0;

// Helper: Get Device Property
SCRSDK::CrError _getDeviceProperty(SCRSDK::CrDeviceHandle device_handle,
                                   SCRSDK::CrDevicePropertyCode code,
                                   SCRSDK::CrDeviceProperty *devProp) {
  std::int32_t nprop = 0;
  SCRSDK::CrDeviceProperty *prop_list = nullptr;
  CrInt32u codeInt = (CrInt32u)code;
  SCRSDK::CrError err = SCRSDK::GetSelectDeviceProperties(
      device_handle, 1, &codeInt, &prop_list, &nprop);
  if (err != SCRSDK::CrError_None)
    return err;
  if (prop_list && nprop >= 1) {
    *devProp = prop_list[0];
  }
  if (prop_list)
    SCRSDK::ReleaseDeviceProperties(device_handle, prop_list);
  return SCRSDK::CrError_None;
}

// Helper: Set Device Property
SCRSDK::CrError _setDeviceProperty(SCRSDK::CrDeviceHandle device_handle,
                                   SCRSDK::CrDevicePropertyCode code,
                                   CrInt64u value) {
  SCRSDK::CrDeviceProperty devProp;
  SCRSDK::CrError err = _getDeviceProperty(device_handle, code, &devProp);
  if (err != SCRSDK::CrError_None)
    return err;

  devProp.SetCurrentValue(value);
  return SCRSDK::SetDeviceProperty(device_handle, &devProp);
}

// Helper to interpret and set values
bool setCameraValue(SCRSDK::CrDeviceHandle device_handle,
                    SCRSDK::CrDevicePropertyCode code, std::string targetDesc) {
  SCRSDK::CrDeviceProperty prop;
  if (_getDeviceProperty(device_handle, code, &prop) != SCRSDK::CrError_None) {
    std::cout << "Failed to get property: 0x" << std::hex << code << "\n";
    return false;
  }

  if (!prop.GetValues() || prop.GetValueSize() == 0) {
    std::cout << "No settable values for property 0x" << std::hex << code
              << "\n";
    return false;
  }

  // Determine element size
  int elemSize = 0;
  switch (prop.GetValueType()) {
  case SCRSDK::CrDataType_UInt32:
    elemSize = 4;
    break;
  case SCRSDK::CrDataType_UInt16:
    elemSize = 2;
    break;
  case SCRSDK::CrDataType_UInt64:
    elemSize = 8;
    break;
  default:
    elemSize = 4;
    break;
  }

  int num = prop.GetValueSize() / elemSize;
  CrInt8u *values = prop.GetValues();
  CrInt64u targetValue = 0;
  bool found = false;

  std::cout << "Searching for " << targetDesc << " in property 0x" << std::hex
            << code << "...\n";

  for (int i = 0; i < num; i++) {
    unsigned long long val = 0;
    if (elemSize == 4)
      val = ((uint32_t *)values)[i];
    else if (elemSize == 2)
      val = ((uint16_t *)values)[i];
    else
      val = ((uint64_t *)values)[i];

    // Check match based on code
    if (code == SCRSDK::CrDeviceProperty_IsoSensitivity) {
      // ISO is simple integer match (e.g. 3200)
      if (std::to_string(val) == targetDesc) {
        targetValue = val;
        found = true;
        break;
      }
    } else if (code == SCRSDK::CrDeviceProperty_ShutterSpeed) {
      // Shutter is (Denom << 16) | Num
      // e.g. 1/500 -> 500 (HI) | 1 (LO) -> 0x01F40001
      // TargetDesc format "1/500"
      uint32_t num = val & 0xFFFF;
      uint32_t den = (val >> 16) & 0xFFFF;
      std::string valStr = std::to_string(num) + "/" + std::to_string(den);

      // Simplify "10/1" to "10" if needed, but usually it's "1/500"
      if (den == 1 && num != 1) { // e.g. 30" -> 30/1
                                  // valStr is "30/1"
                                  // If target is "30", we might want to match.
                                  // But requested is "1/500"
      }

      if (valStr == targetDesc) {
        targetValue = val;
        found = true;
        break;
      }
    }
  }

  if (found) {
    std::cout << "Found match! Setting value: 0x" << std::hex << targetValue
              << "\n";
    SCRSDK::CrError err = _setDeviceProperty(device_handle, code, targetValue);
    if (err == SCRSDK::CrError_None) {
      std::cout << "Property set successfully.\n";
      return true;
    } else {
      std::cout << "Failed to set property: 0x" << std::hex << err << "\n";
    }
  } else {
    std::cout << "Value " << targetDesc << " not found in supported list.\n";
  }
  return false;
}

void inspectCameraSettings(SCRSDK::CrDeviceHandle device_handle) {
  std::cout << "\n--- Inspecting Camera Settings ---\n";

  // Check Shutter Speed (0x0103)
  SCRSDK::CrDeviceProperty prop;
  if (_getDeviceProperty(device_handle, SCRSDK::CrDeviceProperty_ShutterSpeed,
                         &prop) == SCRSDK::CrError_None) {
    std::cout << "Shutter Speed (0x0103):\n";
    std::cout << "  Current: 0x" << std::hex << prop.GetCurrentValue()
              << std::dec << "\n";
  }

  // Check ISO (0x0104)
  if (_getDeviceProperty(device_handle, SCRSDK::CrDeviceProperty_IsoSensitivity,
                         &prop) == SCRSDK::CrError_None) {
    std::cout << "ISO (0x0104):\n";
    std::cout << "  Current: " << std::dec << prop.GetCurrentValue() << "\n";
  }
  std::cout << "--- End Inspection ---\n\n";
}

class DeviceCallback : public SCRSDK::IDeviceCallback {
public:
  DeviceCallback() {};
  ~DeviceCallback() {};

  void OnConnected(SCRSDK::DeviceConnectionVersioin version) {
    CrCout << "Connected to " << g_modelId << " (OnConnected)\n";
    g_connected = true;
    std::lock_guard<std::mutex> lock(g_eventPromiseMutex);
    if (g_eventPromise) {
      g_eventPromise->set_value();
      g_eventPromise = nullptr;
    }
  }

  void OnError(CrInt32u error) {
    printf("Connection error: %s (0x%x)\n", CrErrorString(error).c_str(),
           error);
    std::lock_guard<std::mutex> lock(g_eventPromiseMutex);
    if (g_eventPromise) {
      try {
        g_eventPromise->set_exception(
            std::make_exception_ptr(std::runtime_error("error")));
      } catch (...) {
      }
      g_eventPromise = nullptr;
    }
  }

  void OnDisconnected(CrInt32u error) {
    CrCout << "Disconnected from " << g_modelId << "\n";
    g_connected = false;
    std::lock_guard<std::mutex> lock(g_eventPromiseMutex);
    if (g_eventPromise) {
      try {
        g_eventPromise->set_value();
      } catch (...) {
      }
      g_eventPromise = nullptr;
    }
  }

  void OnNotifyRemoteTransferResult(CrInt32u notify, CrInt32u per,
                                    CrChar *filename) {
    // Update heartbeat
    g_lastProgressTime = std::time(nullptr);

    if (notify == SCRSDK::CrNotify_RemoteTransfer_Result_OK) {
      std::cout << "\rTransfer Complete: " << filename << " (100%)\n";
      g_transferFinished = true;
      if (g_eventPromise) {
        g_eventPromise->set_value();
        g_eventPromise = nullptr;
      }
    } else if (notify == SCRSDK::CrNotify_RemoteTransfer_Result_NG) {
      std::cout << "\nTransfer Failed.\n";
      g_transferFinished = true;
      if (g_eventPromise) {
        g_eventPromise->set_exception(
            std::make_exception_ptr(std::runtime_error("Transfer Failed")));
        g_eventPromise = nullptr;
      }
    } else if (notify == SCRSDK::CrNotify_RemoteTransfer_InProgress) {
      g_transferProgress = per;
      // Print progress on same line
      std::cout << "\rDownloading: " << per << "%   " << std::flush;
    }
  }

  void OnNotifyRemoteTransferResult(CrInt32u notify, CrInt32u per,
                                    CrInt8u *data, CrInt64u size) {
    // Data chunk callback (not used for file saving, but required for
    // interface)
  }

  void OnWarning(CrInt32u warning) {
    if (warning == SCRSDK::CrWarning_Connect_Reconnecting) {
      CrCout << "Reconnecting to " << g_modelId << "\n";
      return;
    }
  }

  void OnCompleteDownload(CrChar *filename, CrInt32u type) {}
  void OnPropertyChanged() {}
  void OnLvPropertyChanged() {}
  void OnPropertyChangedCodes(CrInt32u num, CrInt32u *codes) {}
  void OnLvPropertyChangedCodes(CrInt32u num, CrInt32u *codes) {}
  void OnWarningExt(CrInt32u warning, CrInt32 param1, CrInt32 param2,
                    CrInt32 param3) {}
};

CrString _getModelId(const SCRSDK::ICrCameraObjectInfo *objInfo) {
  CrString id;
  if (CrString(objInfo->GetConnectionTypeName()) == CRSTR("IP")) {
    id = CrString(objInfo->GetMACAddressChar());
  } else {
    id = CrString((CrChar *)objInfo->GetId());
  }
  return CrString(objInfo->GetModel())
      .append(CRSTR(" ("))
      .append(id)
      .append(CRSTR(")"));
}

// Helper to download the latest video
void downloadLatestVideo(int64_t device_handle) {
  std::cout << "Starting Video Transfer Sequence...\n";

  // 1. Set Save Info (Destination)
  // Create "videos" folder
  std::string savePath = "videos";
  if (!fs::exists(savePath)) {
    fs::create_directory(savePath);
  }
  // Get absolute path (Wide string for SDK)
  std::wstring absPathW = fs::absolute(savePath).wstring();
  std::string absPath = fs::absolute(savePath).string(); // For logging
  std::cout << "Saving compressed files to: " << absPath << "\n";

  // Set Save Info - CrChar is likely wchar_t on Windows
  // We use reinterpret_cast or C-style cast to CrChar* which SDK expects
  SCRSDK::CrError err = SCRSDK::SetSaveInfo(
      device_handle, (CrChar *)absPathW.c_str(), (CrChar *)L"", -1);
  if (err != SCRSDK::CrError_None) {
    std::cout << "Failed to SetSaveInfo: 0x" << std::hex << err << "\n";
    return;
  }

  // 2. Get Date List
  SCRSDK::CrCaptureDate *dateList = nullptr;
  CrInt32u dateCount = 0;
  err = SCRSDK::GetRemoteTransferCapturedDateList(
      device_handle, SCRSDK::CrSlotNumber_Slot1, &dateList, &dateCount);

  if (err != SCRSDK::CrError_None || dateCount == 0) {
    std::cout << "No dates found on card or failed to retrieve date list (0x"
              << std::hex << err << ")\n";
    // Try Slot 2?
    return;
  }

  // Take the last date (assuming sorted)
  SCRSDK::CrCaptureDate targetDate = dateList[dateCount - 1];
  printf("Targeting Date: %04d/%02d/%02d\n", targetDate.year, targetDate.month,
         targetDate.day);

  // 3. Get Content List for Date
  SCRSDK::CrContentsInfo *contentsList = nullptr;
  CrInt32u contentCount = 0;
  err = SCRSDK::GetRemoteTransferContentsInfoList(
      device_handle, SCRSDK::CrSlotNumber_Slot1,
      SCRSDK::CrGetContentsInfoListType_Range_Day, &targetDate, 0,
      &contentsList, &contentCount);

  if (err != SCRSDK::CrError_None || contentCount == 0) {
    std::cout << "No contents found for this date.\n";
    SCRSDK::ReleaseRemoteTransferCapturedDateList(device_handle, dateList);
    return;
  }

  // 4. Find Latest Video
  SCRSDK::CrContentsInfo targetContent = contentsList[contentCount - 1];

  // Print details
  std::cout << "Target Content ID: 0x" << std::hex << targetContent.contentId
            << "\n";
  if (targetContent.filesNum > 0) {
    std::cout << "Target File ID: 0x" << std::hex
              << targetContent.files[0].fileId << "\n";
    // Manually print filename as char string for debug (might be garbled if
    // wide, but verifies existence) std::wcout is better but let's try a simple
    // cast to verify it's not empty
    std::wcout << L"Found Item: " << (wchar_t *)targetContent.files[0].filePath
               << L"\n";
  } else {
    std::cout << "Error: No files in content.\n";
    SCRSDK::ReleaseRemoteTransferContentsInfoList(device_handle, contentsList);
    return;
  }

  // 5. Download
  std::cout << "Downloading Video file... (This may take a minute)\n";
  std::promise<void> transferPromise;
  std::future<void> transferFuture = transferPromise.get_future();
  setEventPromise(&transferPromise);

  // Reset trackers
  g_transferFinished = false;
  g_transferProgress = 0;
  g_lastProgressTime = std::time(nullptr);

  // Download
  CrInt32u fileId = targetContent.files[0].fileId;
  CrInt64u divSize = 80 * 1024 * 1024;

  err = SCRSDK::GetRemoteTransferContentsDataFile(
      device_handle, SCRSDK::CrSlotNumber_Slot1, targetContent.contentId,
      fileId, divSize, nullptr, nullptr);

  if (err != SCRSDK::CrError_None) {
    std::cout << "Download request failed: 0x" << std::hex << err << "\n";
    setEventPromise(nullptr);
  } else {
    // Dynamic Wait Loop
    // Wait up to 5 minutes (300s) for large videos
    int maxWaitSeconds = 300;
    int waited = 0;

    while (!g_transferFinished && waited < maxWaitSeconds) {
      if (transferFuture.wait_for(std::chrono::seconds(1)) ==
          std::future_status::ready) {
        break;
      }
      waited++;
      if (waited % 10 == 0) { // Log every 10s if silent
        if (g_transferProgress == 0)
          std::cout << "." << std::flush;
      }
    }

    if (g_transferFinished) {
      std::cout << "\nDownload Sequence Ended.\n";
    } else {
      std::cout << "\nTimeout: Waited " << maxWaitSeconds
                << "s. proceeding to disconnect (which might finish it).\n";
    }
  }

  // Cleanup
  SCRSDK::ReleaseRemoteTransferContentsInfoList(device_handle, contentsList);
  SCRSDK::ReleaseRemoteTransferCapturedDateList(device_handle, dateList);
}

int main() {
  // Initialize SDK with Logging Enabled (1)
  if (!SCRSDK::Init(1)) {
    std::cout << "Failed to initialize SDK.\n";
    return 1;
  }
  std::cout << "SDK Version: " << SCRSDK::GetSDKVersion() << "\n";

  SCRSDK::ICrEnumCameraObjectInfo *enumCameraObjectInfo = nullptr;
  SCRSDK::ICrCameraObjectInfo *objInfo = nullptr;
  int64_t device_handle = 0;
  DeviceCallback deviceCallback;

  // ... (Manual IP setup skipped for brevity, keeping existing) ...
  // [We need to keep the manual IP block, so I will target the specific Init
  // block first]

  // 1. Enumerate Cameras
  auto err = SCRSDK::EnumCameraObjects(&enumCameraObjectInfo, 3);
  if (err != SCRSDK::CrError_None || !enumCameraObjectInfo ||
      enumCameraObjectInfo->GetCount() == 0) {
    std::cout << "No cameras found via discovery.\n";
    // Hardcoded Connection for 10.146.46.203
    // Hardcoded Connection (Default, can be changed)
    std::string ipStr = "10.146.46.203"; // REPLACE WITH YOUR CAMERA IP
    std::cout << "Using hardcoded IP: " << ipStr << "\n";

    // Parse IP string to uint32_t
    uint32_t ipAddress = 0;
    int parts[4] = {0};
    if (sscanf(ipStr.c_str(), "%d.%d.%d.%d", &parts[0], &parts[1], &parts[2],
               &parts[3]) == 4) {
      // Pack IP (Little Endian for SDK?)
      // SDK usually expects network byte order or specific packing.
      // Based on previous code: 10 | (146<<8)... this is Little Endian packing
      // of bytes.
      ipAddress =
          parts[0] | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
    } else {
      std::cout << "Invalid IP format.\n";
    }

    unsigned char mac[6] = {0x34, 0x90, 0xea, 0xf5, 0x43, 0xe5};
    std::string ipStr = "10.146.46.203";

    // Create Object Info manually
    // Model ID is needed. We can try a generic one or ask user.
    // Let's assume ILCE-6700 if available, or just use a known one.
    // The SDK might require exact model ID.
    // CreateCameraObjectInfo.cpp uses CrCameraDeviceModel_ILCE_1 as default if
    // unknown. Let's try to list models or just pick one. For now, let's use a
    // hardcoded common model ID or try to find a generic one. The sample uses
    // codes from CrCommandData.h maybe? No, CrCameraDeviceModelList. Let's
    // assume a6700 is supported or use ILCE-1 as generic fallback.

    // Wait, CreateCameraObjectInfoEthernetConnection needs a model Code.
    // Let's simply iterate or ask user?
    // Actually, let's just try ILCE-6700 code if we can find it, or ILCE-7RM4
    // etc. Better yet, let's look at CameraRemote_SDK.h for the enum.

    // For now, I will use a placeholder and we might need to update it.
    // Sample uses: SCRSDK::CrCameraDeviceModel_ILCE_1

    // Note: We need to include "CrDefines.h" or similar for the model list if
    // it's there. Actually, let's check standard ones. If I use 0 or some
    // generic, it might fail.

    // Let's try to assume ILCE_6700 is in the list.
    // But since I can't easily check the header right now without reading it,
    // and I don't want to break compilation.
    // I'll use a known existing one from the sample: CrCameraDeviceModel_ILCE_1
    // Hopefully it works for connection or is compatible enough.

    // Wait, looking at CreateCameraObjectInfo.cpp:
    // range of models.

    // Let's assume the user has a6700.
    // We'll use a dynamic approach or just hardcode the best guess.
    // I'll try to use a valid one.

    // Use the correct a6700 model ID now that we verified it's in the header
    // Enable SSH Support (Secure Connection) - Required causing 0x820a if
    // Fingerprint missing?
    std::cout << "Creating camera object info (SSH=ON) for IP: " << ipStr
              << "...\n";
    err = SCRSDK::CreateCameraObjectInfoEthernetConnection(
        &objInfo, SCRSDK::CrCameraDeviceModel_ILCE_6700, ipAddress, mac,
        SCRSDK::CrSSHsupport_ON);

    if (!objInfo) {
      std::cout << "Camera object info is NULL after creation attempt.\n";
      if (enumCameraObjectInfo)
        enumCameraObjectInfo->Release();
      SCRSDK::Release();
      return 1;
    }

    if (err != SCRSDK::CrError_None) {
      std::cout << "Failed to create camera object info: 0x" << std::hex << err
                << "\n";
      if (enumCameraObjectInfo)
        enumCameraObjectInfo->Release();
      SCRSDK::Release();
      return 1;
    }

  } else {
    // Auto-select first camera
    objInfo = (SCRSDK::ICrCameraObjectInfo *)
                  enumCameraObjectInfo->GetCameraObjectInfo(0);
  }
  g_modelId = _getModelId(objInfo);
  CrCout << "Found camera: " << g_modelId << "\n";

  // 2. Get Fingerprint (Required for SSH/Secure Connection)
  char fingerprint[256] = {0};
  CrInt32u fingerprintSize = 256;
  std::cout << "Retrieving SSH Fingerprint...\n";

  for (int i = 0; i < 3; ++i) {
    err = SCRSDK::GetFingerprint(objInfo, fingerprint, &fingerprintSize);
    if (err == SCRSDK::CrError_None) {
      std::cout << "Fingerprint retrieved: " << fingerprint << "\n";
      break;
    }
    std::cout << "Fingerprint retry " << i + 1 << " failed (0x" << std::hex
              << err << ").\n";
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }

  if (err != SCRSDK::CrError_None) {
    std::cout << "Failed to get fingerprint. Proceeding without it (likely to "
                 "fail).\n";
    fingerprintSize = 0;
  }

  // 3. Connect
  std::cout << "Connecting...\n";
  std::promise<void> connectPromise;
  std::future<void> connectFuture = connectPromise.get_future();
  setEventPromise(&connectPromise);

  // Pairing Name "Remote" (L"Remote")
  CrInt16u pairingName[] = {'R', 'e', 'm', 'o', 't', 'e', 0};

  // Using Remote Control Mode with Fingerprint and Pairing Name
  // Changed to RemoteTransfer mode to allow downloading the file after
  // recording
  err = SCRSDK::Connect(objInfo, &deviceCallback, &device_handle,
                        SCRSDK::CrSdkControlMode_RemoteTransfer,
                        SCRSDK::CrReconnecting_ON, nullptr,
                        nullptr, // No User/Pass
                        (fingerprintSize > 0 ? fingerprint : nullptr),
                        fingerprintSize, pairingName);

  if (err != SCRSDK::CrError_None) {
    std::cout << "Connect request failed with error: 0x" << std::hex << err
              << "\n";
    // Often 0x8000 ... errors mean network config issues or firewall
  } else {
    // Wait for OnConnected callback
    std::future_status status =
        connectFuture.wait_for(std::chrono::seconds(15));
    if (status != std::future_status::ready) {
      std::cout << "Connection callback timed out.\n";
      SCRSDK::ReleaseDevice(device_handle);
      // Proceed to cleanup
    } else {
      try {
        connectFuture.get(); // check for exceptions
        std::cout << "Camera connected successfully!\n";

        // Inspect Settings (to find the codes for 1/500 and ISO 3200)
        inspectCameraSettings(device_handle);

        // Set Custom Parameters
        std::cout << "Action: Setting Camera Parameters...\n";
        setCameraValue(device_handle, SCRSDK::CrDeviceProperty_IsoSensitivity,
                       "3200");
        setCameraValue(device_handle, SCRSDK::CrDeviceProperty_ShutterSpeed,
                       "1/500");

        // Wait a bit for settings to apply
        std::this_thread::sleep_for(std::chrono::milliseconds(500));

        // Verify Settings
        inspectCameraSettings(device_handle);

        // 3. Start Recording
        std::cout << "Action: START Video Recording\n";
        // Simulate button press
        err =
            SCRSDK::SendCommand(device_handle, SCRSDK::CrCommandId_MovieRecord,
                                SCRSDK::CrCommandParam_Down);
        if (err != SCRSDK::CrError_None)
          printf("Error sending Record Down: 0x%x\n", err);

        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        err =
            SCRSDK::SendCommand(device_handle, SCRSDK::CrCommandId_MovieRecord,
                                SCRSDK::CrCommandParam_Up);
        if (err != SCRSDK::CrError_None)
          printf("Error sending Record Up: 0x%x\n", err);

        std::cout << "Recording... (Waiting 5 seconds)\n";
        for (int i = 0; i < 5; i++) {
          std::cout << "." << std::flush;
          std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        std::cout << "\n";

        // 4. Stop Recording
        std::cout << "Action: STOP Video Recording\n";
        err =
            SCRSDK::SendCommand(device_handle, SCRSDK::CrCommandId_MovieRecord,
                                SCRSDK::CrCommandParam_Down);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        err =
            SCRSDK::SendCommand(device_handle, SCRSDK::CrCommandId_MovieRecord,
                                SCRSDK::CrCommandParam_Up);

        std::cout << "Recording stopped. File should be on camera card.\n";

        // Wait for file closure
        std::cout << "Waiting 5s for file finalization...\n";
        std::this_thread::sleep_for(std::chrono::seconds(5));

        // Download
        downloadLatestVideo(device_handle);

      } catch (const std::exception &e) {
        std::cout << "Exception during connection: " << e.what() << "\n";
      }
    }
  }

  // Cleanup
  if (g_connected) {
    std::cout << "Disconnecting...\n";
    SCRSDK::Disconnect(device_handle);
  }

  // Release
  SCRSDK::ReleaseDevice(device_handle);
  enumCameraObjectInfo->Release();
  SCRSDK::Release();

  std::cout << "Exiting application.\n";
  return 0;
}

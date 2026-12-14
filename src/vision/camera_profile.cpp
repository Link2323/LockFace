#include "camera_profile.h"
#include "webcam_capture_dshow.h"
#include <wincrypt.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <cstdio>

namespace facelogin {
namespace {
using Hash = std::array<unsigned char,32>;
bool Digest(const void* input, ULONG bytes, Hash& hash) {
    DWORD size = static_cast<DWORD>(hash.size());
    return CryptHashCertificate(0,CALG_SHA_256,0,static_cast<const BYTE*>(input),
                                bytes,hash.data(),&size) && size == hash.size();
}

std::wstring DriverVersion(std::wstring path) {
    // DirectShow may append a reference string after the interface GUID.
    auto end = path.rfind(L'}');
    if (end == std::wstring::npos) return {};
    wchar_t id[MAX_DEVICE_ID_LEN]{}, version[128]{};
    DEVPROPTYPE type{};
    ULONG bytes = sizeof(id);
    if (CM_Get_Device_Interface_PropertyW(path.c_str(), &DEVPKEY_Device_InstanceId,
        &type, reinterpret_cast<PBYTE>(id), &bytes, 0) != CR_SUCCESS) {
        path.resize(end+1);
        bytes = sizeof(id);
        if (CM_Get_Device_Interface_PropertyW(path.c_str(), &DEVPKEY_Device_InstanceId,
            &type, reinterpret_cast<PBYTE>(id), &bytes, 0) != CR_SUCCESS) return {};
    }
    DEVINST node{};
    bytes = sizeof(version);
    if (type != DEVPROP_TYPE_STRING || CM_Locate_DevNodeW(&node,id,0) != CR_SUCCESS ||
        CM_Get_DevNode_PropertyW(node,&DEVPKEY_Device_DriverVersion,&type,
            reinterpret_cast<PBYTE>(version),&bytes,0) != CR_SUCCESS ||
        type != DEVPROP_TYPE_STRING) return {};
    return version;
}

bool Valid(const CameraProfile& p) {
    if (p.version != CameraProfile::currentVersion ||
        p.skipped < 0 || p.skipped > 1 || p.cap < -4 || p.cap > -2) return false;
    for (auto v : {p.gain,p.exposure,p.automatic})
        if (v < Response::Unknown || v > Response::Ineffective) return false;
    for (int n : p.deviations) if (n < 0 || n > 3) return false;
    bool evidence = false;
    for (size_t i=0; i<p.lights.size(); ++i) {
        const auto& s = p.lights[i];
        if (!s.Enabled()) {
            if (s.result != Response::Unknown && s.result != Response::Unsupported) return false;
            continue;
        }
        if (p.skipped || s.control != p.controls[i] || s.manual != (i >= p.manualStart) ||
            !s.range.Contains(s.baseline) || !s.range.Contains(s.target) || s.baseline >= s.target ||
            s.responseMs < 0 || s.responseMs > s.settledMs || s.settledMs > 20000 ||
            s.fps10 < 0 || s.fps10 > 10000 ||
            s.result != ClassifyResponse(s.before,s.boosted,s.returned,1)) return false;
        if (s.control == AutoLightControl::Combined) {
            const auto& a = p.lights[s.manual ? p.manualStart : 0];
            const auto& b = p.lights[s.manual ? p.manualStart+1 : 1];
            if (!a.Verified() || !b.Verified() || s.range != a.range ||
                s.baseline != a.baseline || s.target != a.target || s.secondRange != b.range ||
                s.secondBaseline != b.baseline || s.secondTarget != b.target) return false;
        }
        evidence |= s.Verified();
    }
    if (!p.skipped && (p.exposureRange.step <= 0 || p.exposureRange.high <= p.exposureRange.low ||
        (!evidence && p.exposure == Response::Unknown && p.gain != Response::Effective) ||
        (p.gain != Response::Unsupported &&
            (p.gainRange.step <= 0 || p.gainRange.high <= p.gainRange.low)))) return false;
    if (p.cap > -4 && (p.exposure != Response::Effective || p.samples[6].exposure != -4 ||
        p.exposureRange.step != 1)) return false;
    for (const auto& s : p.samples) {
        if (s.settledMs && (!p.exposureRange.Contains(s.exposure) ||
            (p.gain != Response::Unsupported && !p.gainRange.Contains(s.gain)))) return false;
        if (s.luma < 0 || s.luma > 255 || s.responseMs < 0 || s.responseMs > s.settledMs ||
            s.settledMs > 20000 || s.fps10 < 0 || s.fps10 > 10000 ||
            s.changedFps10 < 0 || s.changedFps10 > s.fps10 ||
            s.sharpness1000 < 0 || s.sharpness1000 > 100000) return false;
    }
    for (long v = -3; v <= p.cap; ++v)
        if (!p.exposureRange.Contains(v) || p.samples[v+10].exposure != v ||
            !MotionVerified(p.samples[6],p.samples[v+10])) return false;
    return true;
}

struct Record {
    CameraProfile profile;
    Hash checksum;
};
static_assert(std::is_trivially_copyable_v<Record>);
} // namespace

std::wstring CameraRecordBase(const WebcamCaptureDS& camera, const std::wstring& dir) {
    if (camera.DevicePath().empty() || camera.CaptureMode().empty() || dir.empty()) return {};
    auto driver = DriverVersion(camera.DevicePath());
    if (driver.empty()) return {};
    auto key = camera.DevicePath()+L"|"+camera.CaptureMode()+L"|"+driver+L"|"+
        std::to_wstring(CameraProfile::currentVersion);
    Hash hash{};
    if (!Digest(key.data(),static_cast<ULONG>(key.size()*sizeof(wchar_t)),hash)) return {};
    std::wstring base = dir + L"\\data\\camera-";
    constexpr wchar_t hex[] = L"0123456789abcdef";
    for (auto b : hash) {
        base += hex[b>>4];
        base += hex[b&15];
    }
    return base;
}

bool MatchesControls(WebcamCaptureDS& camera, const CameraProfile& p) {
    if (p.skipped) return true;
    ControlRange e{}, g{};
    if (!camera.GetExposureRange(&e.low,&e.high,&e.step)) e = {};
    if (!camera.GetGainRange(&g.low,&g.high,&g.step)) g = {};
    // Check auxiliary ranges and baselines individually at the time of use.
    return p.exposureRange == e && p.gainRange == g;
}

bool LoadProfile(const std::wstring& base, CameraProfile& profile) {
    if (base.empty()) return false;
    FILE* file{};
    if (_wfopen_s(&file,(base+L".profile").c_str(),L"rb")) return false;
    Record record{};
    bool read = fread(&record,sizeof(record),1,file)==1 && fgetc(file)==EOF && !ferror(file);
    fclose(file);
    Hash hash{};
    if (!read || !Digest(&record.profile,sizeof(CameraProfile),hash) ||
        hash != record.checksum || !Valid(record.profile)) return false;
    profile = record.profile;
    return true;
}

bool SaveProfile(const std::wstring& base, const CameraProfile& profile) {
    if (base.empty() || !Valid(profile)) return false;
    Record record{profile,{}};
    if (!Digest(&record.profile,sizeof(CameraProfile),record.checksum)) return false;
    auto path = base+L".profile";
    auto tmp = path+L"."+std::to_wstring(GetCurrentProcessId())+L"."+
               std::to_wstring(GetTickCount64())+L".tmp";
    HANDLE file = CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,0,nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written{};
    bool ok = WriteFile(file,&record,sizeof(record),&written,nullptr) &&
              written == sizeof(record) && FlushFileBuffers(file);
    CloseHandle(file);
    if (ok && MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(tmp.c_str());
    return false;
}
} // namespace facelogin

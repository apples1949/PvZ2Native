/* csdk.glucentralservices.util.AndroidPlatform
 *
 * Glu Central Services' Java platform layer. The native side of GCS (bundled
 * inside libPVZ2.so) uses this class for the device description, its private
 * storage directory, a tiny string store and the SharedPreferences-backed
 * "properties" it keeps its consent/analytics state in.
 *
 * On a device these are plain Java calls. In this port every one of them used
 * to fall through unhooked and return NULL, which leaves GCS without a storage
 * directory, without a device id and -- the part that stalls the game right
 * after the age gate -- without the "first run" answer it uses to decide
 * whether to create that state or wait for a server-provided one. The game
 * then sits on a background-only screen with nothing left to do.
 *
 * Everything here is file-backed below the game's own userdata/ directory, so
 * GCS sees a stable install across launches. Nothing reaches the network.
 *
 * The Java signatures (read off classes4.dex):
 *   privateFilePath()String           -- the private DIRECTORY (no arguments)
 *   isNewInstall()boolean             -- <privateFilePath>/tags does not exist
 *   getFromStringStore(String)String
 *   setToStringStore(String,String)void
 *   getScreenSize()String             -- "minXmaxY"
 *   getETC2IfSupported()String
 *   readProperties(String,String[])String[]
 *   writeProperties(String,String[])void
 */

#include <pvz2native/dex/dex.h>

#include <pvz2native/dependencies/dependency.h>
#include <pvz2native/runtime/guest_memmap.h>

#include <pvz2native/game/symbols.h>
#include <pvz2native/surface.h>

#include <cstdio>
#include <filesystem>
#include <cstring>
#include <vector>
#include <map>
#include <mutex>
#include <string>

namespace pvz2native {
namespace dex {
namespace {

constexpr const char *kClass = "csdk/glucentralservices/util/AndroidPlatform";

/* GCS's private directory. privateFilePath() is documented to return the
 * directory itself, and GCS appends its own names ("/tags", "/pim", ...). */
constexpr const char *kPrivateDir = "userdata/gcs";

struct KvStore {
    std::mutex lock;
    bool loaded = false;
    std::map<std::string, std::map<std::string, std::string>> files;

    void load() {
        if (loaded) return;
        loaded = true;
        std::FILE *f = std::fopen("userdata/gcs_store.dat", "rb");
        if (f == nullptr) return;
        char line[2048];
        while (std::fgets(line, sizeof(line), f) != nullptr) {
            std::string s(line);
            if (!s.empty() && s.back() == '\n') s.pop_back();
            const std::size_t a = s.find('\t');
            const std::size_t b = s.find('\t', a == std::string::npos ? 0 : a + 1);
            const std::size_t c = s.find('\t', b == std::string::npos ? 0 : b + 1);
            if (a == std::string::npos || b == std::string::npos || c == std::string::npos) continue;
            files[s.substr(0, a)][s.substr(a + 1, b - a - 1)] = s.substr(c + 1);
        }
        std::fclose(f);
    }

    void save() {
        std::FILE *f = std::fopen("userdata/gcs_store.dat", "wb");
        if (f == nullptr) return;
        for (const auto &file : files) {
            for (const auto &kv : file.second) {
                std::fprintf(f, "%s\t%s\t\t%s\n", file.first.c_str(), kv.first.c_str(),
                             kv.second.c_str());
            }
        }
        std::fclose(f);
    }
};

KvStore &store() {
    static KvStore s;
    return s;
}

bool file_exists(const char *path) {
    if (std::FILE *f = std::fopen(path, "rb")) {
        std::fclose(f);
        return true;
    }
    return false;
}

}  // namespace

namespace gcs_platform {

/* Ensures userdata/ and userdata/gcs/ exist on the host filesystem. The
 * engine's own stdio layer creates userdata/ lazily, but GCS asks for its
 * directory before anything has been written. */
void ensure_private_dir() {
    static bool once = false;
    if (once) return;
    once = true;
    std::error_code ec;
    std::filesystem::create_directories(kPrivateDir, ec);
    /* GCS keeps its tags as files below <private>/tags ("app_version",
     * "SDK_CONFIG_GLUCENTRALSERVICES", ...). The directory has to exist before
     * the first write: GCS does not create it itself, and a failed write is
     * exactly what leaves it without an analytics id ("add to pending queue")
     * and stalls the consent flow. */
    std::filesystem::create_directories(std::string(kPrivateDir) + "/tags", ec);
}

}  // namespace gcs_platform

namespace {

/* String privateFilePath() -- the directory GCS may keep files in. */
void private_file_path(DexCall &d) {
    gcs_platform::ensure_private_dir();
    d.ret_string(kPrivateDir);
}

/* boolean isNewInstall() -- true until GCS has created <private>/tags. This is
 * what makes GCS bootstrap its consent/tags state on a fresh install instead of
 * waiting for state a previous run (or a server) should have left behind. */
void is_new_install(DexCall &d) {
    std::string tags = std::string(kPrivateDir) + "/tags";
    d.ret_bool(!file_exists(tags.c_str()));
}

/* --- GCS's async Java calls and their native callbacks -------------------
 *
 * GCS asks the Java platform to do things asynchronously (fetch a URL, show a
 * consent page, download a file) and the Java side calls a native method back
 * when it is done. The port has no Java, so an unhooked request never produces
 * a callback: GCS waits for one forever. That is what the game does after the
 * age gate -- the personalization/Tags sync never answers and the screen stays
 * empty. Every one of these hooks answers the request immediately, between
 * frames, through the very native the engine registered.
 *
 * The callbacks (JNI signatures from classes4.dex):
 *   onHTTPResponse(J I [B String)      (long id, int code, byte[] body, String integrity)
 *   onDownloadResponse(J I String)
 *   onShowConsentComplete(J String)
 *   onShowWebViewComplete(J String, String)
 */
void fire_gcs_callback(const char *method, std::uint32_t id_lo, std::uint32_t id_hi,
                       const std::vector<std::uint32_t> &extra) {
    const std::uint32_t fn = find_native_method(kClass, method);
    if (fn == 0) {
        std::printf("pvz2: [gcs] %s is not registered -- dropping the completion\n", method);
        return;
    }
    /* env, thiz, then the jlong as the r2:r3 pair, then the remaining words. */
    std::vector<std::uint32_t> args = {kJniEnvPtrAddr, 0u, id_lo, id_hi};
    args.insert(args.end(), extra.begin(), extra.end());
    call_guest_between_frames_n(fn, args.data(), (int)args.size());
}

/* void sendHTTPRequest(String url, String method, String[] headers, String body,
 *                      long id, long timeoutMS)
 * There is no network here: report a failed transfer (code 0, no body, no
 * integrity code) so the caller takes its offline path instead of waiting. */
void send_http_request(DexCall &d) {
    const std::string url = d.string_arg(0);
    const std::uint32_t id_lo = d.arg(4);
    const std::uint32_t id_hi = d.arg(5);
    std::printf("pvz2: [gcs] sendHTTPRequest %s -> offline\n", url.c_str());
    fire_gcs_callback("onHTTPResponse", id_lo, id_hi, {0u /*code*/, 0u /*body*/, 0u /*integrity*/});
}

/* void downloadFile(String url, String path, long id, long timeout, boolean) */
void download_file(DexCall &d) {
    const std::string url = d.string_arg(0);
    const std::uint32_t id_lo = d.arg(2);
    const std::uint32_t id_hi = d.arg(3);
    std::printf("pvz2: [gcs] downloadFile %s -> offline\n", url.c_str());
    fire_gcs_callback("onDownloadResponse", id_lo, id_hi, {0u /*code*/, 0u /*err*/});
}

/* void showConsent(long id, long eventId, Activity activity, String config)
 * No WebView exists; answer the completion straight away. */
void show_consent(DexCall &d) {
    std::printf("pvz2: [gcs] showConsent -> completing immediately\n");
    fire_gcs_callback("onShowConsentComplete", d.arg(0), d.arg(1), {0u});
}

/* void showWebView(long id, Activity activity, String url, String config) */
void show_web_view(DexCall &d) {
    std::printf("pvz2: [gcs] showWebView -> completing immediately\n");
    fire_gcs_callback("onShowWebViewComplete", d.arg(0), 0u, {0u, 0u});
}

/* String getFromStringStore(String key) */
void get_from_string_store(DexCall &d) {
    const std::string key = d.string_arg(0);
    KvStore &s = store();
    std::lock_guard<std::mutex> lk(s.lock);
    s.load();
    for (const auto &file : s.files) {
        auto it = file.second.find(key);
        if (it != file.second.end()) {
            d.ret_string(it->second);
            return;
        }
    }
    d.ret_string("");
}

/* void setToStringStore(String key, String value) */
void set_to_string_store(DexCall &d) {
    const std::string key = d.string_arg(0);
    const std::string value = d.string_arg(1);
    if (key.empty()) return;
    KvStore &s = store();
    std::lock_guard<std::mutex> lk(s.lock);
    s.load();
    s.files["gcs"][key] = value;
    s.save();
}

/* String getScreenSize() -- the Java side reports "minXmaxY". */
void get_screen_size(DexCall &d) {
    std::uint32_t w = pvz2_surface_width(), h = pvz2_surface_height();
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%ux%u", w < h ? w : h, w < h ? h : w);
    d.ret_string(buf);
}

/* String getETC2IfSupported() -- the texture format the device supports; an
 * empty string means "not detected", which is a normal answer. */
void get_etc2(DexCall &d) { d.ret_string(""); }

/* String getCpuName() etc. */
void get_cpu_name(DexCall &d) { d.ret_string("ARMv7 Processor rev 1 (v7l)"); }
void get_gpu_vendor(DexCall &d) { d.ret_string("Qualcomm"); }
void get_gpu_name(DexCall &d) { d.ret_string("Adreno (TM) 650"); }
void get_application_id(DexCall &d) { d.ret_string("com.ea.game.pvz2_row"); }
void get_application_version(DexCall &d) { d.ret_string(sym().version); }
void get_language(DexCall &d) { d.ret_string("en"); }
void get_locale(DexCall &d) { d.ret_string("en_US"); }

/* String generateUUID() -- stable per install (kept in the store). */
void generate_uuid(DexCall &d) {
    KvStore &s = store();
    std::lock_guard<std::mutex> lk(s.lock);
    s.load();
    auto it = s.files["gcs"].find("__uuid");
    if (it == s.files["gcs"].end()) {
        const std::string uuid = "4C2F1A60-9C3B-4E58-8F0A-6C1B2E9D7A31";
        s.files["gcs"]["__uuid"] = uuid;
        s.save();
        d.ret_string(uuid);
        return;
    }
    d.ret_string(it->second);
}

/* void writeProperties(String name, String[] pairs) -- SharedPreferences. The
 * pairs are (key, value, key, value, ...); the array is a plain buffer of
 * jstring handles in guest memory. */
void write_properties(DexCall &d) {
    const std::string name = d.string_arg(0);
    const std::uint32_t arr = d.arg(1);
    if (name.empty() || arr == 0) return;
    KvStore &s = store();
    std::lock_guard<std::mutex> lk(s.lock);
    s.load();
    for (std::uint32_t i = 0;; i += 2) {
        const std::uint32_t key = d.c.read32(arr + i * 4);
        const std::uint32_t val = d.c.read32(arr + (i + 1) * 4);
        if (key == 0) break;
        if (val == 0) continue;
        s.files[name][d.c.cstr(key, 256)] = d.c.cstr(val, 1024);
        if (i > 256) break;
    }
    s.save();
}

/* String[] readProperties(String name, String[] keys) -- SharedPreferences.
 * Returns (key, value, key, value, ...) for the keys that exist. The result is
 * a plain buffer of jstring handles, which is what an object array is in this
 * port. */
void read_properties(DexCall &d) {
    const std::string name = d.string_arg(0);
    const std::uint32_t keys = d.arg(1);
    std::vector<std::string> pairs;
    KvStore &s = store();
    std::lock_guard<std::mutex> lk(s.lock);
    s.load();
    auto fit = s.files.find(name);
    if (keys != 0 && fit != s.files.end()) {
        for (std::uint32_t i = 0; i < 512; ++i) {
            const std::uint32_t k = d.c.read32(keys + i * 4);
            if (k == 0) break;
            const std::string key = d.c.cstr(k, 256);
            auto it = fit->second.find(key);
            if (it != fit->second.end()) {
                pairs.push_back(key);
                pairs.push_back(it->second);
            }
        }
    }
    const std::uint32_t n = (std::uint32_t)pairs.size();
    const std::uint32_t arr = d.c.rt->heap.alloc((n != 0 ? n : 1) * 4);
    for (std::uint32_t i = 0; i < n; ++i) d.c.write32(arr + i * 4, d.c.dup_cstr(pairs[i]));
    set_array_length(arr, n);
    d.ret(arr);
}

/* boolean readAssetAsString -- the only callers are optional telemetry; an
 * empty file is a valid answer. */
void read_asset(DexCall &d) { d.ret_string(""); }

/* boolean checkPrivateDirectoryExists(String, boolean) -- the directory is
 * created lazily by the store above; report it as present so GCS does not try
 * to remove it. */
void private_dir_exists(DexCall &d) { d.ret_bool(true); }

/* boolean removePrivateData(String) -- nothing is ever removed off-device. */
void remove_private_data(DexCall &d) { d.ret_bool(true); }

}  // namespace

void register_gcs_platform(HookTable &t) {
    t.add(kClass, "privateFilePath", private_file_path);
    t.add(kClass, "isNewInstall", is_new_install);
    t.add(kClass, "getFromStringStore", get_from_string_store);
    t.add(kClass, "setToStringStore", set_to_string_store);
    t.add(kClass, "getScreenSize", get_screen_size);
    t.add(kClass, "getETC2IfSupported", get_etc2);
    t.add(kClass, "getCpuName", get_cpu_name);
    t.add(kClass, "getGpuDeviceVendor", get_gpu_vendor);
    t.add(kClass, "getGpuDeviceName", get_gpu_name);
    t.add(kClass, "getApplicationID", get_application_id);
    t.add(kClass, "getApplicationVersion", get_application_version);
    t.add(kClass, "getLanguage", get_language);
    t.add(kClass, "getLocale", get_locale);
    t.add(kClass, "generateUUID", generate_uuid);
    t.add(kClass, "writeProperties", write_properties);
    t.add(kClass, "readProperties", read_properties);
    t.add(kClass, "sendHTTPRequest", send_http_request);
    t.add(kClass, "downloadFile", download_file);
    t.add(kClass, "showConsent", show_consent);
    t.add(kClass, "showWebView", show_web_view);
    t.add(kClass, "readAssetAsString", read_asset);
    t.add(kClass, "checkPrivateDirectoryExists", private_dir_exists);
    t.add(kClass, "removePrivateData", remove_private_data);
}

}  // namespace dex
}  // namespace pvz2native

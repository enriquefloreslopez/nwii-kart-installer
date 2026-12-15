// JNI bridge of the installer app (libnwinstaller.so): disc probe/extraction
// (RVZ, or ISO + the user's keys.bin), the tool chain (libnwiitools.so:
// recompile, postprocess, texture pack, overrides) and the on-device build
// driver (nwii_build.h). Every entry point blocks the calling (service worker)
// thread; progress is not called back into Java (tool callbacks may come from
// worker threads) but kept here and polled with Native.progress().
#include <jni.h>

#include <android/log.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>

#include "../../nWiiRuntime/src/install/disc_installer.h"
#include "nwii/nwii_tools.h"
#include "nwii_build.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "nwii-installer", __VA_ARGS__)

namespace {

std::mutex g_mu;
std::string g_stage, g_msg;
long long g_done = 0, g_total = 0;
std::atomic<int> g_temp{-1};
volatile int g_cancel = 0;

void set_progress(const char* stage, long long done, long long total, const std::string& msg) {
    std::lock_guard<std::mutex> l(g_mu);
    g_stage = stage ? stage : "";
    g_done = done;
    g_total = total;
    g_msg = msg;
}

std::string str(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string r(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return r;
}
jstring jstr(JNIEnv* env, const std::string& s) { return env->NewStringUTF(s.c_str()); }
// null = ok
jstring result(JNIEnv* env, int rc, const std::string& err) { return rc == 0 ? nullptr : jstr(env, err); }

void tool_cb(void*, const char* stage, int done, int total, const char* message) {
    set_progress(stage, done, total, message ? message : "");
    if (message && *message) LOGI("%s %d/%d %s", stage ? stage : "", done, total, message);
}

std::string tool_error(const char* what) {
    const char* e = nwii_last_error();
    return std::string(what) + ": " + (e && *e ? e : "error");
}

int read_temp(void*) { return g_temp.load(); }

void build_cb(const NwiiBuildProgress* p, void*) {
    static const char* names[] = {"start", "done", "skip", "requeue", "pause", "FAIL", "link", "status"};
    char m[256];
    std::snprintf(m, sizeof m, "%s|%s|%u|%u|%d|%.0f", names[p->event & 7], p->name ? p->name : "",
                  p->mem_avail_kb / 1024, p->swap_free_kb / 1024, p->temp_c, p->seconds);
    set_progress(p->event == NWII_BUILD_LINK ? "link" : "compile", p->done, p->total, m);
    if (p->event != NWII_BUILD_STATUS) LOGI("build %s", m);
}

}  // namespace

#define FN(name) Java_org_nwiirecomp_installer_Native_##name

extern "C" {

JNIEXPORT jstring JNICALL FN(progress)(JNIEnv* env, jclass) {
    std::lock_guard<std::mutex> l(g_mu);
    return jstr(env, g_stage + "\t" + std::to_string(g_done) + "\t" + std::to_string(g_total) + "\t" + g_msg);
}

JNIEXPORT void JNICALL FN(setTemperature)(JNIEnv*, jclass, jint c) { g_temp = c; }
JNIEXPORT void JNICALL FN(cancel)(JNIEnv*, jclass) { g_cancel = 1; }
JNIEXPORT void JNICALL FN(resetCancel)(JNIEnv*, jclass) { g_cancel = 0; }

// {game_id, title, dol_sha256} or {"", error}
JNIEXPORT jobjectArray JNICALL FN(probe)(JNIEnv* env, jclass, jstring image, jstring keys) {
    nwii::install::DiscInfo info;
    std::string err;
    const bool ok = nwii::install::probe_image(str(env, image), str(env, keys), info, err);
    jobjectArray a = env->NewObjectArray(3, env->FindClass("java/lang/String"), nullptr);
    if (ok) {
        env->SetObjectArrayElement(a, 0, jstr(env, info.game_id));
        env->SetObjectArrayElement(a, 1, jstr(env, info.title));
        env->SetObjectArrayElement(a, 2, jstr(env, info.dol_sha256));
    } else {
        env->SetObjectArrayElement(a, 0, jstr(env, ""));
        env->SetObjectArrayElement(a, 1, jstr(env, err));
    }
    return a;
}

JNIEXPORT jstring JNICALL FN(extract)(JNIEnv* env, jclass, jstring image, jstring keys, jstring out) {
    std::string err;
    const bool ok = nwii::install::install_image(
        str(env, image), str(env, keys), str(env, out),
        [](const nwii::install::InstallProgress& p) {
            set_progress("extract", (long long)p.done_bytes, (long long)p.total_bytes, p.current);
            return g_cancel == 0;
        },
        err);
    return ok ? nullptr : jstr(env, err);
}

JNIEXPORT jstring JNICALL FN(recompile)(JNIEnv* env, jclass, jstring recipe, jstring game, jstring out) {
    const std::string r = str(env, recipe), g = str(env, game), o = str(env, out);
    const int rc = nwii_recompile(r.c_str(), g.c_str(), o.c_str(), tool_cb, nullptr);
    return result(env, rc, tool_error("recompile"));
}

JNIEXPORT jstring JNICALL FN(postprocess)(JNIEnv* env, jclass, jstring exp, jstring recipe, jint threads) {
    const std::string e = str(env, exp), r = str(env, recipe);
    const int rc = nwii_postprocess(e.c_str(), r.c_str(), threads, tool_cb, nullptr);
    return result(env, rc, tool_error("postprocess"));
}

JNIEXPORT jstring JNICALL FN(texpack)(JNIEnv* env, jclass, jstring game, jstring out, jstring recipe, jint threads) {
    const std::string g = str(env, game), o = str(env, out), r = str(env, recipe);
    const int rc = nwii_build_texpack(g.c_str(), o.c_str(), r.c_str(), threads, tool_cb, nullptr);
    return result(env, rc, tool_error("texpack"));
}

JNIEXPORT jstring JNICALL FN(overrides)(JNIEnv* env, jclass, jstring game, jstring out) {
    const std::string g = str(env, game), o = str(env, out);
    const int rc = nwii_build_overrides(g.c_str(), o.c_str(), tool_cb, nullptr);
    return result(env, rc, tool_error("overrides"));
}

JNIEXPORT jstring JNICALL FN(tcInstall)(JNIEnv* env, jclass, jstring apk, jstring libdir, jstring tcdir) {
    char err[1024] = "";
    const std::string a = str(env, apk), l = str(env, libdir), t = str(env, tcdir);
    set_progress("toolchain", 0, 0, "");
    const int rc = nwii_tc_install(a.c_str(), l.c_str(), t.c_str(), err, sizeof err);
    return result(env, rc, err);
}

// Returns the NwiiBuildResult code; the message goes to *errOut[0].
JNIEXPORT jint JNICALL FN(build)(JNIEnv* env, jclass, jstring tc, jstring libdir, jstring exp, jstring obj,
                                 jstring out, jstring opt, jstring profile, jstring order, jint minMemMb,
                                 jint maxTempC, jobjectArray errOut) {
    const std::string s_tc = str(env, tc), s_lib = str(env, libdir), s_exp = str(env, exp), s_obj = str(env, obj),
                      s_out = str(env, out), s_opt = str(env, opt), s_prof = str(env, profile),
                      s_order = str(env, order);
    NwiiBuildConfig c{};
    c.toolchain_dir = s_tc.c_str();
    c.native_lib_dir = s_lib.c_str();
    c.export_dir = s_exp.c_str();
    c.obj_dir = s_obj.c_str();
    c.output = s_out.empty() ? nullptr : s_out.c_str();
    c.opt = s_opt.empty() ? nullptr : s_opt.c_str();
    c.profile = s_prof.empty() ? nullptr : s_prof.c_str();
    c.symbol_order = s_order.empty() ? nullptr : s_order.c_str();
    c.jobs = 1;  // one clang job on these tablets (see nwii_build.h)
    c.min_mem_mb = unsigned(minMemMb);
    c.max_temp_c = maxTempC;
    c.read_temp_c = read_temp;
    c.callback = build_cb;
    c.cancel = &g_cancel;
    char err[1024] = "";
    const int rc = nwii_build_game(&c, err, sizeof err);
    if (errOut && env->GetArrayLength(errOut) > 0) env->SetObjectArrayElement(errOut, 0, jstr(env, err));
    return rc;
}

JNIEXPORT jstring JNICALL FN(verify)(JNIEnv* env, jclass, jstring lib) {
    char err[1024] = "";
    const std::string l = str(env, lib);
    const int rc = nwii_build_verify(l.c_str(), err, sizeof err);
    LOGI("verify %s: %d %s", l.c_str(), rc, err);
    return result(env, rc, err);
}

}  // extern "C"

package org.nwiirecomp.installer;

/** JNI of libnwinstaller.so (installer/native/nwii_installer_jni.cpp). Every
 *  call blocks; progress is polled with {@link #progress()}. Methods returning
 *  String give null on success, else the error message. */
final class Native {
    static {
        System.loadLibrary("nwinstaller");
    }

    private Native() {}

    /** "stage \t done \t total \t message" of the running step. */
    static native String progress();

    static native void setTemperature(int celsius);

    static native void cancel();

    static native void resetCancel();

    /** {gameId, title, mainDolSha256} or {"", error}. keys may be "" for .rvz. */
    static native String[] probe(String image, String keys);

    static native String extract(String image, String keys, String outDir);

    static native String recompile(String recipe, String gameDir, String exportDir);

    static native String postprocess(String exportDir, String recipe, int threads);

    static native String texpack(String gameDir, String outDir, String recipe, int threads);

    static native String overrides(String gameDir, String outDir);

    static native String tcInstall(String apk, String nativeLibDir, String toolchainDir);

    /** NwiiBuildResult (0 ok, 5 low memory, 6 thermal: rerun to resume); message in err[0]. */
    static native int build(String toolchainDir, String nativeLibDir, String exportDir, String objDir,
                            String output, String opt, String profile, String symbolOrder,
                            int minMemMb, int maxTempC, String[] err);

    static native String verify(String libgame);
}

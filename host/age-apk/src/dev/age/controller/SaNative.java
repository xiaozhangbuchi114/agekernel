package dev.age.controller;

import java.io.IOException;

/** In-process SA (Standalone) mailbox client; requires no root or external bridge. */
final class SaNative {
    static {
        System.loadLibrary("agebootpatch");
    }

    private SaNative() {
    }

    private static native int nativePrepare();

    private static native String nativeStatus() throws IOException;

    private static native String nativeList() throws IOException;

    private static native String nativeServices() throws IOException;

    private static native String nativeLoad(byte[] image) throws IOException;

    private static native String nativeUnload(long moduleId) throws IOException;

    static synchronized void prepare() throws IOException {
        int status = nativePrepare();
        if (status != 0) {
            throw new IOException("SA prepare failed: " + status);
        }
    }

    static synchronized String status() throws IOException {
        return nativeStatus();
    }

    static synchronized String list() throws IOException {
        return nativeList();
    }

    static synchronized String services() throws IOException {
        return nativeServices();
    }

    static synchronized String load(byte[] image) throws IOException {
        return nativeLoad(image);
    }

    static synchronized String unload(long moduleId) throws IOException {
        return nativeUnload(moduleId);
    }
}

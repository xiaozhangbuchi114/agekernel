package dev.age.controller;

import java.io.File;
import java.io.IOException;

/** Native Android boot.img patcher backed by libagebootpatch.so. */
final class BootPatcher {
    static {
        System.loadLibrary("agebootpatch");
    }

    private BootPatcher() {
    }

    private static native String nativePatch(String inputPath, String outputPath);

    static void patch(File input, File output) throws IOException {
        String error = nativePatch(input.getAbsolutePath(), output.getAbsolutePath());
        if (error != null && !error.isEmpty()) {
            throw new IOException(error);
        }
    }
}

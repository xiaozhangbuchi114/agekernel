package dev.age.controller;

import android.content.Context;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;

/**
 * Client for the AGE control channel.
 *
 * This process never mmaps /dev/ageipc and holds no privilege: all register
 * access is performed as root by the native bridge (an executable packaged as
 * an asset). This class only deploys it to /data/local/tmp, invokes it via
 * su, and parses its k=v output.
 */
final class AgeBridge {
    static final String DEVICE_PATH = "/data/local/tmp/age_bridge";
    static final String RINGMAP_ASSET = "age_ring_map.ko";
    static final String RINGMAP_ASSET_54 = "age_ring_map_5.4.ko";
    static final String RINGMAP_ASSET_510 = "age_ring_map_5.10.ko";
    static final String RINGMAP_ASSET_515 = "age_ring_map_5.15.ko";
    static final String RINGMAP_ASSET_66 = "age_ring_map_6.6.ko";
    static final String RINGMAP_ASSET_612 = "age_ring_map_6.12.ko";
    static final String RINGMAP_ASSET_618 = "age_ring_map_6.18.ko";
    static final String RINGMAP_PATH = "/data/local/tmp/age/age_ring_map.ko";
    private static final int TIMEOUT_SECONDS = 20;

    /** Result of one su invocation. */
    static final class Result {
        final int code;
        final String output;

        Result(int code, String output) {
            this.code = code;
            this.output = output;
        }

        boolean ok() {
            return code == 0;
        }
    }

    /** Runtime information shown on the home page; fields mirror bridge status output. */
    static final class Status {
        final Map<String, String> values = new LinkedHashMap<>();

        long number(String key) {
            String raw = values.get(key);
            if (raw == null || raw.isEmpty()) {
                return 0L;
            }
            try {
                return Long.decode(raw);
            } catch (NumberFormatException error) {
                return 0L;
            }
        }

        String text(String key, String fallback) {
            String raw = values.get(key);
            return raw == null || raw.isEmpty() ? fallback : raw;
        }

        boolean has(String key) {
            return values.containsKey(key);
        }
    }

    /** Loaded XOX module. */
    static final class Module {
        final long id;
        final int state;
        final String name;

        Module(long id, int state, String name) {
            this.id = id;
            this.state = state;
            this.name = name;
        }

        String stateLabel() {
            switch (state) {
                case 1:
                    return "装载中";
                case 2:
                    return "运行中";
                case 3:
                    return "静止中";
                case 4:
                    return "已隔离";
                default:
                    return "空";
            }
        }

        boolean running() {
            return state == 2;
        }
    }

    private final Context context;
    private String kernelReleaseCache;
    private String mode = "auto";
    private boolean useSa;

    AgeBridge(Context context) {
        this.context = context;
    }

    void resetSa() {
        useSa = false;
    }

    void useSaMode() {
        useSa = true;
    }

    boolean usingSa() {
        return useSa;
    }

    void setModeAuto() {
        mode = "auto";
    }

    void setModeFromStatus(String statusMode) {
        if ("SA".equals(statusMode)) {
            mode = "sa";
        } else if ("LKM".equals(statusMode)) {
            mode = "lkm";
        } else {
            mode = "auto";
        }
    }

    private String bridgeCommand(String arguments) {
        return "AGE_MODE=" + mode + " " + DEVICE_PATH + " " + arguments;
    }

    private String kernelRelease() {
        if (kernelReleaseCache == null) {
            Result result = su("uname -r");
            String output = result.output == null ? "" : result.output.trim();
            int newline = output.indexOf('\n');
            if (newline >= 0) {
                output = output.substring(0, newline).trim();
            }
            if (output.isEmpty()) {
                output = String.valueOf(System.getProperty("os.version", ""));
            }
            kernelReleaseCache = output.trim();
        }
        return kernelReleaseCache;
    }

    private String ringMapAssetName() {
        String release = kernelRelease();
        if (release.startsWith("5.4.")) {
            return RINGMAP_ASSET_54;
        }
        if (release.startsWith("5.10.")) {
            return RINGMAP_ASSET_510;
        }
        if (release.startsWith("5.15.")) {
            return RINGMAP_ASSET_515;
        }
        if (release.startsWith("6.6.")) {
            return RINGMAP_ASSET_66;
        }
        if (release.startsWith("6.12.")) {
            return RINGMAP_ASSET_612;
        }
        if (release.startsWith("6.18.")) {
            return RINGMAP_ASSET_618;
        }
        return null;
    }

    /** Whether root is available (KernelSU / Magisk must grant it first). */
    boolean hasRoot() {
        Result result = su("id");
        return result.output != null && result.output.contains("uid=0");
    }

    /** Read the uid field from su identity; returns an empty string when unavailable. */
    String readIdentity() {
        Result result = su("id");
        for (String part : result.output.trim().split("\\s+")) {
            if (part.startsWith("uid=")) {
                return part;
            }
        }
        return "";
    }

    /** Deploy bridge: copy the asset to cache, move it to /data/local/tmp as root, and ensure the kernel module is loaded. */
    void deploy() throws IOException {
        File cached = new File(context.getCacheDir(), "age_bridge");
        copyAsset("age_bridge", cached, true);
        String command = "cp '" + cached.getAbsolutePath() + "' " + DEVICE_PATH
                + " && chmod 755 " + DEVICE_PATH;
        Result result = su(command);
        if (!result.ok()) {
            throw new IOException(result.output.trim());
        }
    }

    boolean ringMapLoaded() {
        return su("grep -q '233 msm_smem' /proc/devices && echo yes").output.contains("yes");
    }

    boolean tryEnsureRingMap() {
        if (ringMapLoaded()) {
            return true;
        }
        try {
            ensureRingMap();
            return ringMapLoaded();
        } catch (IOException | RuntimeException error) {
            return false;
        }
    }

    private static byte[] readFile(File file) throws IOException {
        try (FileInputStream input = new FileInputStream(file);
             ByteArrayOutputStream output = new ByteArrayOutputStream()) {
            byte[] buffer = new byte[16384];
            int count;
            while ((count = input.read(buffer)) >= 0) {
                output.write(buffer, 0, count);
            }
            return output.toByteArray();
        }
    }

    private static String readCString(byte[] data, int offset, int limit) {
        int end = offset;
        while (end < limit && data[end] != 0) {
            end++;
        }
        return new String(data, offset, end - offset, StandardCharsets.US_ASCII);
    }

    /** Patch the .modinfo vermagic line to the running kernel release. */
    private static void patchVermagic(File source, File target, String release)
            throws IOException {
        byte[] data = readFile(source);
        if (data.length < 64 || data[0] != 0x7f || data[1] != 'E'
                || data[2] != 'L' || data[3] != 'F' || data[4] != 2
                || data[5] != 1) {
            throw new IOException("内核模块不是 ELF64 小端文件");
        }
        ByteBuffer input = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        long sectionHeaderOffset = input.getLong(40);
        int sectionHeaderSize = input.getShort(58) & 0xffff;
        int sectionCount = input.getShort(60) & 0xffff;
        int nameTableIndex = input.getShort(62) & 0xffff;
        if (sectionHeaderOffset <= 0 || sectionHeaderSize < 64
                || sectionCount == 0 || nameTableIndex >= sectionCount
                || sectionHeaderOffset
                + (long) sectionHeaderSize * sectionCount > data.length) {
            throw new IOException("ELF section header 无效");
        }
        int nameEntry = (int) sectionHeaderOffset
                + nameTableIndex * sectionHeaderSize;
        long nameTableOffset = input.getLong(nameEntry + 24);
        long nameTableSize = input.getLong(nameEntry + 32);
        if (nameTableOffset < 0 || nameTableSize < 0
                || nameTableOffset + nameTableSize > data.length) {
            throw new IOException("ELF shstrtab 无效");
        }
        int modinfoEntry = -1;
        for (int index = 0; index < sectionCount; index++) {
            int entry = (int) sectionHeaderOffset
                    + index * sectionHeaderSize;
            long nameOffset = input.getInt(entry) & 0xffffffffL;
            if (nameOffset >= nameTableSize) {
                continue;
            }
            String name = readCString(data,
                    (int) (nameTableOffset + nameOffset),
                    (int) (nameTableOffset + nameTableSize));
            if (".modinfo".equals(name)) {
                modinfoEntry = entry;
                break;
            }
        }
        if (modinfoEntry < 0) {
            throw new IOException("内核模块缺少 .modinfo");
        }
        long modinfoOffset = input.getLong(modinfoEntry + 24);
        long modinfoSize = input.getLong(modinfoEntry + 32);
        if (modinfoOffset < 0 || modinfoSize <= 0
                || modinfoOffset + modinfoSize > data.length) {
            throw new IOException("ELF .modinfo 无效");
        }
        byte[] modinfo = new byte[(int) modinfoSize];
        System.arraycopy(data, (int) modinfoOffset, modinfo, 0, modinfo.length);
        int keyStart = -1;
        int keyEnd = -1;
        String oldVermagic = null;
        for (int position = 0; position < modinfo.length; ) {
            int end = position;
            while (end < modinfo.length && modinfo[end] != 0) {
                end++;
            }
            String item = new String(modinfo, position, end - position,
                    StandardCharsets.US_ASCII);
            if (item.startsWith("vermagic=")) {
                keyStart = position;
                keyEnd = end;
                oldVermagic = item.substring("vermagic=".length());
                break;
            }
            position = end + 1;
        }
        if (oldVermagic == null || keyStart < 0) {
            throw new IOException("内核模块缺少 vermagic");
        }
        int space = oldVermagic.indexOf(' ');
        String suffix = space >= 0 ? oldVermagic.substring(space)
                : " SMP preempt mod_unload modversions aarch64";
        byte[] replacement = ("vermagic=" + release + suffix + "\0")
                .getBytes(StandardCharsets.US_ASCII);
        byte[] newModinfo = new byte[modinfo.length - (keyEnd + 1 - keyStart)
                + replacement.length];
        System.arraycopy(modinfo, 0, newModinfo, 0, keyStart);
        System.arraycopy(replacement, 0, newModinfo, keyStart,
                replacement.length);
        if (keyEnd + 1 < modinfo.length) {
            System.arraycopy(modinfo, keyEnd + 1, newModinfo,
                    keyStart + replacement.length,
                    modinfo.length - (keyEnd + 1));
        }
        int appendedOffset = (data.length + 7) & ~7;
        byte[] output = new byte[appendedOffset + newModinfo.length];
        System.arraycopy(data, 0, output, 0, data.length);
        System.arraycopy(newModinfo, 0, output, appendedOffset,
                newModinfo.length);
        ByteBuffer patched = ByteBuffer.wrap(output).order(ByteOrder.LITTLE_ENDIAN);
        patched.putLong(modinfoEntry + 24, appendedOffset);
        patched.putLong(modinfoEntry + 32, newModinfo.length);
        try (FileOutputStream stream = new FileOutputStream(target)) {
            stream.write(output);
        }
    }

    /** Check whether the 233 msm_smem device is registered; load the version-matched LKM after a reboot if needed. */
    void ensureRingMap() throws IOException {
        if (ringMapLoaded()) {
            return;
        }
        String asset = ringMapAssetName();
        if (asset == null || !hasAsset(asset)) {
            asset = hasAsset(RINGMAP_ASSET) ? RINGMAP_ASSET : null;
        }
        if (asset == null) {
            throw new IOException("缺少内核模块 " + RINGMAP_PATH);
        }
        File cachedKo = new File(context.getCacheDir(), asset);
        copyAsset(asset, cachedKo, false);
        File patchedKo = new File(context.getCacheDir(), "age_ring_map.ko");
        String release = kernelRelease();
        if (release.isEmpty()) {
            throw new IOException("无法读取内核版本");
        }
        patchVermagic(cachedKo, patchedKo, release);
        Result stage = su("mkdir -p /data/local/tmp/age && cp '"
                + patchedKo.getAbsolutePath() + "' " + RINGMAP_PATH
                + " && chmod 644 " + RINGMAP_PATH);
        if (!stage.ok()) {
            throw new IOException("释放内核模块失败：" + stage.output.trim());
        }
        Result load = su("insmod " + RINGMAP_PATH);
        if (!load.ok() && !ringMapLoaded()) {
            throw new IOException("insmod 失败：" + load.output.trim());
        }
        if (!ringMapLoaded()) {
            throw new IOException("age_ring_map.ko 已加载但未发现 233 msm_smem");
        }
    }

    boolean deployed() {
        return su("test -x " + DEVICE_PATH + " && echo yes").output.contains("yes");
    }

    /** API published by a module via service_publish. */
    static final class Service {
        final String uuid;
        final int version;
        final long provider;
        final int methods;
        final long flags;
        String name = "";
        String description = "";

        Service(String uuid, int version, long provider, int methods, long flags) {
            this.uuid = uuid;
            this.version = version;
            this.provider = provider;
            this.methods = methods;
            this.flags = flags;
        }
    }

    List<Service> services() throws IOException {
        String output = useSa ? SaNative.services()
                : su(bridgeCommand("services")).output;
        List<Service> services = new ArrayList<>();
        Service pending = null;
        for (String line : output.split("\n")) {
            String trimmed = line.trim();
            if (trimmed.startsWith("name=") && pending != null) {
                pending.name = trimmed.substring(5).trim();
                continue;
            }
            if (trimmed.startsWith("doc=") && pending != null) {
                pending.description = trimmed.substring(4).trim();
                continue;
            }
            if (!trimmed.startsWith("api=")) {
                continue;
            }
            String uuid = "";
            int version = 0;
            long provider = 0L;
            int methods = 0;
            long flags = 0L;
            String name = "";
            String description = "";
            for (String field : trimmed.split(" ")) {
                int split = field.indexOf('=');
                if (split <= 0) {
                    continue;
                }
                String key = field.substring(0, split);
                String value = field.substring(split + 1);
                try {
                    switch (key) {
                        case "api":
                            uuid = value;
                            break;
                        case "ver":
                            version = Integer.decode(value);
                            break;
                        case "provider":
                            provider = Long.decode(value);
                            break;
                        case "methods":
                            methods = Integer.decode(value);
                            break;
                        case "flags":
                            flags = Long.decode(value);
                            break;
                        default:
                            break;
                    }
                } catch (NumberFormatException ignored) {
                    // Keep fields parsed so far
                }
            }
            Service service = new Service(uuid, version, provider, methods, flags);
            services.add(service);
            pending = service;
        }
        return services;
    }

    private static Status parseStatusText(String output) {
        Status status = new Status();
        for (String line : output.split("\n")) {
            int split = line.indexOf('=');
            if (split <= 0) {
                continue;
            }
            status.values.put(line.substring(0, split).trim(),
                    line.substring(split + 1).trim());
        }
        return status;
    }

    Status saStatus() throws IOException {
        String output = SaNative.status();
        Status status = parseStatusText(output);
        if (!status.has("runtime")) {
            throw new IOException(output.trim());
        }
        useSa = true;
        return status;
    }

    Status status() throws IOException {
        if (useSa) {
            return saStatus();
        }
        Result result = su(bridgeCommand("status"));
        Status status = parseStatusText(result.output);
        if (!result.ok() || !status.has("runtime")) {
            throw new IOException(status.text("error", result.output.trim()));
        }
        return status;
    }

    List<Module> modules() throws IOException {
        String output;
        boolean ok = true;
        if (useSa) {
            output = SaNative.list();
        } else {
            Result result = su(bridgeCommand("list"));
            output = result.output;
            ok = result.ok();
        }
        List<Module> modules = new ArrayList<>();
        for (String line : output.split("\n")) {
            String trimmed = line.trim();
            if (!trimmed.startsWith("id=") || !trimmed.contains("name=")) {
                continue;
            }
            long id = 0L;
            int state = 0;
            String name = trimmed.substring(trimmed.indexOf("name=") + 5);
            for (String field : trimmed.split(" ")) {
                int split = field.indexOf('=');
                if (split <= 0) {
                    continue;
                }
                String key = field.substring(0, split);
                String value = field.substring(split + 1);
                try {
                    if ("id".equals(key)) {
                        id = Long.decode(value);
                    } else if ("state".equals(key)) {
                        state = Integer.decode(value);
                    }
                } catch (NumberFormatException ignored) {
                    // Keep defaults; the UI will still show the module name.
                }
            }
            modules.add(new Module(id, state, name));
        }
        if (!ok && modules.isEmpty()) {
            throw new IOException(output.trim());
        }
        return modules;
    }

    /** Upload a module image so AGE can verify, load and start it. */
    String load(File image) throws IOException {
        if (useSa) {
            byte[] data = readFile(image);
            String output = SaNative.load(data).trim();
            if (!output.startsWith("load status=0")) {
                throw new IOException(explain(output));
            }
            return output;
        }
        File cached = new File(context.getCacheDir(), "age_upload.xox");
        copyFile(image, cached);
        String staged = "/data/local/tmp/age_upload.xox";
        Result copy = su("cp '" + cached.getAbsolutePath() + "' " + staged
                + " && chmod 644 " + staged);
        if (!copy.ok()) {
            throw new IOException(copy.output.trim());
        }
        return loadPath(staged);
    }

    /** Ask bridge to load a module directly from a device path (must be root-readable). */
    String loadPath(String devicePath) throws IOException {
        if (useSa) {
            return load(new File(devicePath));
        }
        Result result = su(bridgeCommand("load " + devicePath));
        String output = result.output.trim();
        if (!result.ok() || !output.startsWith("load status=0")) {
            throw new IOException(explain(output));
        }
        return output;
    }

    /** Have root stage a file from any path into /data/local/tmp, bypassing app storage permissions. */
    String stageForRoot(String sourcePath, String stagedPath) throws IOException {
        Result result = su("cp '" + sourcePath + "' " + stagedPath
                + " && chmod 644 " + stagedPath);
        if (!result.ok()) {
            throw new IOException(result.output.trim());
        }
        return stagedPath;
    }

    /** Replace status=-N in bridge output with the AGE status name for readability. */
    static String explain(String output) {
        int marker = output.indexOf("status=");
        if (marker < 0) {
            return output;
        }
        int start = marker + 7;
        int end = start;
        if (end < output.length() && output.charAt(end) == '-') {
            end++;
        }
        while (end < output.length() && Character.isDigit(output.charAt(end))) {
            end++;
        }
        try {
            int code = Integer.parseInt(output.substring(start, end));
            return code == 0 ? output : "AGE 返回 " + statusName(code) + " (" + code + ")";
        } catch (NumberFormatException error) {
            return output;
        }
    }

    /** Matches the age_status enum in include/age/types.h. */
    static String statusName(int code) {
        switch (code) {
            case 0:
                return "OK";
            case -1:
                return "EINVAL";
            case -2:
                return "ENOMEM";
            case -3:
                return "ENOENT";
            case -4:
                return "EEXIST";
            case -5:
                return "EBUSY";
            case -6:
                return "EPERM";
            case -7:
                return "EVERSION";
            case -8:
                return "EQUARANTINED";
            case -9:
                return "ESTALE";
            case -10:
                return "ENOSPC";
            case -11:
                return "ESTATE";
            case -12:
                return "ETIMEOUT";
            case -13:
                return "EPANIC";
            case -14:
                return "ENOTSUP";
            case -15:
                return "ECORRUPT";
            default:
                return "E" + code;
        }
    }

    /** Extract the module id from bridge load output; returns 0 if not found. */
    static long moduleIdFrom(String output) {
        int marker = output.indexOf("id=");
        if (marker < 0) {
            return 0L;
        }
        int start = marker + 3;
        int end = start;
        while (end < output.length() && Character.isDigit(output.charAt(end))) {
            end++;
        }
        if (end == start) {
            return 0L;
        }
        try {
            return Long.parseLong(output.substring(start, end));
        } catch (NumberFormatException error) {
            return 0L;
        }
    }

    File cacheDir() {
        return context.getCacheDir();
    }

    /** Copy any local file (including a cached file from a content URI). */
    void copyFileToCache(File source, File target) throws IOException {
        copyFile(source, target);
    }

    String unload(long moduleId) throws IOException {
        if (useSa) {
            String output = SaNative.unload(moduleId).trim();
            if (!output.contains("unload status=0")) {
                throw new IOException(explain(output));
            }
            return output;
        }
        Result result = su(bridgeCommand("unload " + moduleId));
        String output = result.output.trim();
        if (!result.ok() || !output.contains("unload status=0")) {
            throw new IOException(output);
        }
        return output;
    }

    /** Copy a content:// selection into cache for load(). */
    void copyFromUri(android.net.Uri uri, File target) throws IOException {
        try (InputStream input = context.getContentResolver().openInputStream(uri)) {
            if (input == null) {
                throw new IOException("无法读取所选文件");
            }
            try (OutputStream output = new FileOutputStream(target)) {
                byte[] buffer = new byte[64 * 1024];
                int read;
                while ((read = input.read(buffer)) > 0) {
                    output.write(buffer, 0, read);
                }
            }
        }
    }

    Result su(String command) {
        Process process = null;
        try {
            process = new ProcessBuilder("su", "-c", command)
                    .redirectErrorStream(true)
                    .start();
            ByteArrayOutputStream buffer = new ByteArrayOutputStream();
            try (InputStream input = process.getInputStream()) {
                byte[] chunk = new byte[8192];
                int read;
                while ((read = input.read(chunk)) > 0) {
                    buffer.write(chunk, 0, read);
                }
            }
            if (!process.waitFor(TIMEOUT_SECONDS, TimeUnit.SECONDS)) {
                process.destroyForcibly();
                return new Result(-1, "su 超时（" + TIMEOUT_SECONDS + "s）");
            }
            return new Result(process.exitValue(),
                    buffer.toString(StandardCharsets.UTF_8.name()));
        } catch (IOException error) {
            return new Result(-1, "su 不可用：" + error.getMessage());
        } catch (InterruptedException error) {
            Thread.currentThread().interrupt();
            return new Result(-1, "执行被中断");
        } finally {
            if (process != null) {
                process.destroy();
            }
        }
    }

    private boolean hasAsset(String name) {
        try (InputStream ignored = context.getAssets().open(name)) {
            return true;
        } catch (IOException error) {
            return false;
        }
    }

    private void copyAsset(String name, File target, boolean executable) throws IOException {
        try (InputStream input = context.getAssets().open(name);
             OutputStream output = new FileOutputStream(target)) {
            byte[] buffer = new byte[64 * 1024];
            int read;
            while ((read = input.read(buffer)) > 0) {
                output.write(buffer, 0, read);
            }
        }
        if (executable && !target.setExecutable(true)) {
            throw new IOException("无法设置 bridge 可执行权限");
        }
    }

    private void copyFile(File source, File target) throws IOException {
        try (InputStream input = new java.io.FileInputStream(source);
             OutputStream output = new FileOutputStream(target)) {
            byte[] buffer = new byte[64 * 1024];
            int read;
            while ((read = input.read(buffer)) > 0) {
                output.write(buffer, 0, read);
            }
        }
    }
}

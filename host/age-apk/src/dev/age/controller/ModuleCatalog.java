package dev.age.controller;

import android.util.Base64;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.List;

/**
 * Open-source XOX module catalog hosted by the Gitee age-xox repository.
 */
final class ModuleCatalog {
    static final String CATALOG_URL =
            "https://gitee.com/api/v5/repos/su-qiufeng/age-xox/contents/modules.json?ref=main";
    static final String CONTENTS_BASE =
            "https://gitee.com/api/v5/repos/su-qiufeng/age-xox/contents/modules/";
    static final String CONTENTS_REF = "?ref=main";

    private static final int MAX_CATALOG_BYTES = 256 * 1024;
    private static final int MAX_MODULE_BYTES = 32 * 1024 * 1024;
    private static final int CONNECT_TIMEOUT_MS = 15000;
    private static final int READ_TIMEOUT_MS = 20000;

    static final class Entry {
        final String id;
        final String name;
        final String title;
        final String description;
        final String version;
        final String file;
        final String url;
        final String sha256;
        final long size;

        Entry(String id, String name, String title, String description,
              String version, String file, String url, String sha256, long size) {
            this.id = id;
            this.name = name;
            this.title = title;
            this.description = description;
            this.version = version;
            this.file = file;
            this.url = url;
            this.sha256 = sha256;
            this.size = size;
        }

        String displayTitle() {
            return title == null || title.isEmpty() ? name : title;
        }
    }

    private ModuleCatalog() {
    }

    static List<Entry> fetch() throws IOException {
        JSONObject catalog = fetchCatalogObject();
        JSONArray modules = catalog.optJSONArray("modules");
        List<Entry> entries = new ArrayList<>();
        if (modules == null) {
            return entries;
        }
        for (int index = 0; index < modules.length(); index++) {
            JSONObject item = modules.optJSONObject(index);
            if (item == null) {
                continue;
            }
            String id = item.optString("id", "");
            String name = item.optString("name", id);
            String file = item.optString("file", id.isEmpty() ? "" : id + ".xox");
            if (id.isEmpty() || name.isEmpty() || file.isEmpty()) {
                continue;
            }
            entries.add(new Entry(
                    id,
                    name,
                    item.optString("title", name),
                    item.optString("description", ""),
                    item.optString("version", ""),
                    file,
                    item.optString("url", ""),
                    item.optString("sha256", ""),
                    item.optLong("size", 0L)));
        }
        return entries;
    }

    static void download(Entry entry, File target) throws IOException {
        IOException firstError = null;
        if (entry.url != null && !entry.url.isEmpty()) {
            try {
                downloadUrl(entry.url, target, MAX_MODULE_BYTES);
                verify(entry, target);
                return;
            } catch (IOException error) {
                firstError = error;
                //noinspection ResultOfMethodCallIgnored
                target.delete();
            }
        }
        try {
            downloadFromContents(entry, target);
            verify(entry, target);
        } catch (IOException error) {
            //noinspection ResultOfMethodCallIgnored
            target.delete();
            if (firstError != null) {
                throw new IOException(firstError.getMessage() + " / " + error.getMessage());
            }
            throw error;
        }
    }

    private static JSONObject fetchCatalogObject() throws IOException {
        byte[] raw = readAll(CATALOG_URL, MAX_CATALOG_BYTES);
        try {
            JSONObject result = new JSONObject(new String(raw, StandardCharsets.UTF_8));
            if ("base64".equals(result.optString("encoding"))
                    && result.has("content")) {
                byte[] decoded = Base64.decode(result.getString("content"),
                        Base64.DEFAULT);
                result = new JSONObject(new String(decoded, StandardCharsets.UTF_8));
            }
            return result;
        } catch (JSONException error) {
            throw new IOException("invalid module catalog", error);
        }
    }

    private static void downloadFromContents(Entry entry, File target)
            throws IOException {
        String location = CONTENTS_BASE + entry.file + CONTENTS_REF;
        byte[] raw = readAll(location, MAX_MODULE_BYTES + MAX_CATALOG_BYTES);
        try {
            JSONObject wrapper = new JSONObject(new String(raw, StandardCharsets.UTF_8));
            if (!"base64".equals(wrapper.optString("encoding"))) {
                throw new IOException("unexpected Gitee contents response");
            }
            byte[] data = Base64.decode(wrapper.getString("content"),
                    Base64.DEFAULT);
            if (data.length > MAX_MODULE_BYTES) {
                throw new IOException("module image is too large");
            }
            try (OutputStream output = new FileOutputStream(target)) {
                output.write(data);
            }
        } catch (JSONException error) {
            throw new IOException("invalid Gitee contents response", error);
        }
    }

    private static void downloadUrl(String location, File target, int maxBytes)
            throws IOException {
        HttpURLConnection connection = open(location);
        try {
            int status = connection.getResponseCode();
            if (status < 200 || status >= 300) {
                throw new IOException("HTTP " + status);
            }
            InputStream input = connection.getInputStream();
            try (OutputStream output = new FileOutputStream(target)) {
                byte[] buffer = new byte[64 * 1024];
                int total = 0;
                int read;
                while ((read = input.read(buffer)) > 0) {
                    total += read;
                    if (total > maxBytes) {
                        throw new IOException("module image is too large");
                    }
                    output.write(buffer, 0, read);
                }
            } finally {
                input.close();
            }
        } finally {
            connection.disconnect();
        }
    }

    private static byte[] readAll(String location, int maxBytes) throws IOException {
        HttpURLConnection connection = open(location);
        try {
            int status = connection.getResponseCode();
            if (status < 200 || status >= 300) {
                throw new IOException("HTTP " + status);
            }
            ByteArrayOutputStream output = new ByteArrayOutputStream();
            InputStream input = connection.getInputStream();
            try {
                byte[] buffer = new byte[16 * 1024];
                int total = 0;
                int read;
                while ((read = input.read(buffer)) > 0) {
                    total += read;
                    if (total > maxBytes) {
                        throw new IOException("response is too large");
                    }
                    output.write(buffer, 0, read);
                }
            } finally {
                input.close();
            }
            return output.toByteArray();
        } finally {
            connection.disconnect();
        }
    }

    private static HttpURLConnection open(String location) throws IOException {
        HttpURLConnection connection =
                (HttpURLConnection) new URL(location).openConnection();
        connection.setConnectTimeout(CONNECT_TIMEOUT_MS);
        connection.setReadTimeout(READ_TIMEOUT_MS);
        connection.setInstanceFollowRedirects(true);
        connection.setRequestProperty("User-Agent", "AGE-Controller/0.1.2");
        connection.setRequestProperty("Accept", "*/*");
        connection.setRequestProperty("Accept-Encoding", "identity");
        return connection;
    }

    private static void verify(Entry entry, File target) throws IOException {
        if (entry.size > 0 && target.length() != entry.size) {
            throw new IOException("module size mismatch");
        }
        if (entry.sha256 == null || entry.sha256.isEmpty()) {
            return;
        }
        String expected = entry.sha256.toLowerCase(java.util.Locale.US);
        String actual = digest(target);
        if (!expected.equals(actual)) {
            throw new IOException("module checksum mismatch");
        }
    }

    private static String digest(File file) throws IOException {
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            try (InputStream input = new BufferedInputStream(
                    new java.io.FileInputStream(file))) {
                byte[] buffer = new byte[64 * 1024];
                int read;
                while ((read = input.read(buffer)) > 0) {
                    digest.update(buffer, 0, read);
                }
            }
            StringBuilder value = new StringBuilder();
            for (byte item : digest.digest()) {
                value.append(String.format(java.util.Locale.US, "%02x", item & 0xff));
            }
            return value.toString();
        } catch (NoSuchAlgorithmException error) {
            throw new IOException("SHA-256 unavailable", error);
        }
    }
}

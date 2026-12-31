package dev.age.controller;

import android.content.Context;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * Local copies of installed modules.
 *
 * The AGE resident is not persistent: modules exist only in memory and are
 * lost after a reboot or another fastboot boot. Keep installed .xox files in
 * the app's private directory and reload them in the next AGE boot generation
 * so "install once" persists. The index stores one "display name<TAB>filename"
 * per line.
 */
final class ModuleStore {
    static final class Entry {
        final String displayName;
        final File file;

        Entry(String displayName, File file) {
            this.displayName = displayName;
            this.file = file;
        }
    }

    private static final String INDEX_NAME = "index.tsv";
    private final Context context;
    private final File directory;

    ModuleStore(Context context) {
        this.context = context;
        this.directory = new File(context.getFilesDir(), "modules");
    }

    List<Entry> list() {
        List<Entry> entries = new ArrayList<>();
        File index = new File(directory, INDEX_NAME);
        if (!index.isFile()) {
            return entries;
        }
        try (InputStream input = new FileInputStream(index)) {
            byte[] raw = new byte[(int) index.length()];
            int read = input.read(raw);
            if (read <= 0) {
                return entries;
            }
            String text = new String(raw, 0, read, StandardCharsets.UTF_8);
            for (String line : text.split("\n")) {
                int tab = line.indexOf('\t');
                if (tab <= 0) {
                    continue;
                }
                String name = line.substring(0, tab).trim();
                String fileName = line.substring(tab + 1).trim();
                File file = new File(directory, fileName);
                if (file.isFile()) {
                    entries.add(new Entry(name, file));
                }
            }
        } catch (IOException ignored) {
            // Treat a corrupted index as empty; saving rebuilds it.
        }
        return entries;
    }

    int count() {
        return list().size();
    }

    /** Copy a module into the storage directory, overwriting an existing file. */
    Entry save(File source, String displayName) throws IOException {
        if (!directory.isDirectory() && !directory.mkdirs()) {
            throw new IOException("cannot create " + directory);
        }
        String safe = displayName.replaceAll("[^A-Za-z0-9._-]", "_");
        if (safe.isEmpty()) {
            safe = "module";
        }
        String fileName = safe + ".xox";
        File target = new File(directory, fileName);
        try (InputStream input = new FileInputStream(source);
             OutputStream output = new FileOutputStream(target)) {
            byte[] buffer = new byte[64 * 1024];
            int read;
            while ((read = input.read(buffer)) > 0) {
                output.write(buffer, 0, read);
            }
        }
        List<Entry> entries = list();
        StringBuilder index = new StringBuilder();
        boolean replaced = false;
        for (Entry entry : entries) {
            if (entry.file.getName().equals(fileName)) {
                index.append(displayName).append('\t').append(fileName).append('\n');
                replaced = true;
            } else {
                index.append(entry.displayName).append('\t')
                        .append(entry.file.getName()).append('\n');
            }
        }
        if (!replaced) {
            index.append(displayName).append('\t').append(fileName).append('\n');
        }
        try (OutputStream output = new FileOutputStream(new File(directory, INDEX_NAME))) {
            output.write(index.toString().getBytes(StandardCharsets.UTF_8));
        }
        return new Entry(displayName, target);
    }

    /** Remove an entry and its file by display name or filename. */
    void remove(String displayName, File file) {
        List<Entry> entries = list();
        StringBuilder index = new StringBuilder();
        for (Entry entry : entries) {
            if (entry.file.getName().equals(file.getName())) {
                //noinspection ResultOfMethodCallIgnored
                entry.file.delete();
                continue;
            }
            index.append(entry.displayName).append('\t')
                    .append(entry.file.getName()).append('\n');
        }
        try (OutputStream output = new FileOutputStream(new File(directory, INDEX_NAME))) {
            output.write(index.toString().getBytes(StandardCharsets.UTF_8));
        } catch (IOException ignored) {
            // The next save overwrites the index.
        }
    }

    File exportDir() {
        File dir = context.getExternalFilesDir(null);
        return dir != null ? dir : context.getFilesDir();
    }
}

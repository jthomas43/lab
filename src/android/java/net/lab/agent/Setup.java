package net.lab.agent;

import android.content.Context;
import android.content.SharedPreferences;
import android.system.Os;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.Map;

/**
 * Where things live on the device, and the preparation of the app's home
 * directory.
 *
 * The programs (lab-agent, iperf3) are packaged as native libraries, the only
 * place Android will run an app's own executables from. Their directory
 * changes whenever the app is updated, so the links to them in ~/bin are made
 * again on every start.
 */
final class Setup {
    static final String PREFS = "lab";

    final File home, lib, bin, log, key;

    Setup(Context context) {
        home = context.getFilesDir();
        lib = new File(context.getApplicationInfo().nativeLibraryDir);
        bin = new File(home, "bin");
        log = new File(home, "agent.log");
        key = new File(home, ".lab/key");
    }

    static SharedPreferences prefs(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    String program(String name) {
        return new File(lib, "lib" + name + ".so").getPath();
    }

    /** The environment every program is started with. */
    void environment(Map<String, String> env) {
        env.put("HOME", home.getPath());
        env.put("LAB_HOME", home.getPath()); // read by the user database built into iperf3
        env.put("PATH", bin.getPath() + ":/system/bin");
        env.put("TMPDIR", new File(home, "tmp").getPath());
    }

    /**
     * Creates directories and links, and writes the device's key where the
     * agent reads it. Safe to call again. Also clears out what the version of
     * the app that used ssh left behind.
     */
    synchronized void prepare(String keyText) throws Exception {
        for (String dir : new String[] {".lab", "bin", "tmp"}) {
            new File(home, dir).mkdirs();
        }
        Os.chmod(home.getPath(), 0700);

        for (String name : new String[] {"ssh", "ssh-keygen", "sshd", "scp", "iperf3"}) {
            new File(bin, name).delete();
        }
        Os.symlink(program("iperf3"), new File(bin, "iperf3").getPath());

        for (String old : new String[] {".ssh/id_ed25519", ".ssh/id_ed25519.pub", ".ssh/authorized_keys", ".ssh/known_hosts",
                                        ".ssh", "etc/host_key", "etc/host_key.pub", "etc/sshd_config", "etc", ".lab/lab-agent"}) {
            new File(home, old).delete();
        }

        if (keyText != null && !keyText.trim().isEmpty()) {
            write(key, keyText.trim() + "\n");
            Os.chmod(key.getPath(), 0600);
        }
    }

    /** The end of the log, at most `max` bytes of it. */
    String logTail(int max) {
        try (FileInputStream in = new FileInputStream(log)) {
            long skip = log.length() - max;
            if (skip > 0) in.skip(skip);
            return new String(readAll(in), StandardCharsets.UTF_8);
        } catch (IOException e) {
            return "";
        }
    }

    static byte[] readAll(InputStream in) throws IOException {
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        in.close();
        return out.toByteArray();
    }

    static void write(File file, String text) throws IOException {
        try (OutputStream out = new FileOutputStream(file)) {
            out.write(text.getBytes(StandardCharsets.UTF_8));
        }
    }

    static void copy(File from, File to) throws IOException {
        try (OutputStream out = new FileOutputStream(to)) {
            out.write(readAll(new FileInputStream(from)));
        }
    }
}

package net.lab.agent;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.wifi.WifiManager;
import android.os.IBinder;
import android.os.PowerManager;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileWriter;
import java.io.IOException;
import java.io.InputStreamReader;
import java.net.InetAddress;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/**
 * Keeps the device in the lab: runs `lab-agent connect`, which connects out
 * to the lab server and does what it says, and starts it again if it exits.
 *
 * A foreground service with wake and wifi locks, so Android leaves it running
 * with the screen off.
 */
public class AgentService extends Service {
    static final String ACTION_STOP = "net.lab.agent.STOP";
    private static final String CHANNEL = "agent";
    private static final long MAX_LOG = 256 * 1024;

    private Setup setup;
    private Thread supervisor;
    private volatile boolean stopping;
    private volatile Process agent;
    private PowerManager.WakeLock wakeLock;
    private WifiManager.WifiLock wifiLock;

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && ACTION_STOP.equals(intent.getAction())) {
            Setup.prefs(this).edit().putBoolean("running", false).apply();
            stopSelf();
            return START_NOT_STICKY;
        }
        startForeground(1, notification());
        if (supervisor == null) {
            setup = new Setup(this);
            Setup.prefs(this).edit().putBoolean("running", true).apply();

            PowerManager power = (PowerManager) getSystemService(Context.POWER_SERVICE);
            wakeLock = power.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "lab:agent");
            wakeLock.acquire();
            WifiManager wifi = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            wifiLock = wifi.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "lab:agent");
            wifiLock.acquire();

            supervisor = new Thread(new Runnable() {
                @Override
                public void run() {
                    supervise();
                }
            }, "supervisor");
            supervisor.start();
        }
        return START_STICKY; // if Android kills the app, start the service again
    }

    @Override
    public void onDestroy() {
        stopping = true;
        if (supervisor != null) supervisor.interrupt();
        stop(agent);
        if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
        if (wifiLock != null && wifiLock.isHeld()) wifiLock.release();
        log("app", "stopped");
        super.onDestroy();
    }

    private void supervise() {
        SharedPreferences prefs = Setup.prefs(this);
        try {
            setup.prepare(prefs.getString("key", ""));
            // Programs left behind by an earlier run of the app, or by the
            // version of it that used ssh.
            for (String name : new String[] {"labagent", "ssh", "sshd"}) {
                new ProcessBuilder("/system/bin/pkill", "-f", "lib" + name + ".so").start().waitFor();
            }
        } catch (Exception e) {
            log("app", "setup failed: " + e);
            stopSelf();
            return;
        }
        log("app", "started");

        while (!stopping) {
            try {
                if (!alive(agent)) {
                    List<String> command = agentCommand(prefs);
                    if (command != null) agent = start("agent", command);
                }
                Thread.sleep(3000);
            } catch (InterruptedException e) {
                break;
            } catch (Exception e) {
                log("app", e.toString());
                try {
                    Thread.sleep(10000);
                } catch (InterruptedException interrupted) {
                    break;
                }
            }
        }
    }

    /** The `lab-agent connect` command line, or null if the settings are incomplete. */
    private List<String> agentCommand(SharedPreferences prefs) throws IOException {
        String id = prefs.getString("id", "").trim();
        String server = prefs.getString("server", "").trim();
        int colon = server.lastIndexOf(':');
        if (id.isEmpty() || colon <= 0 || !setup.key.exists()) {
            log("app", "no device id, server (HOST:PORT) or key set: open the app and fill them in");
            stopping = true;
            stopSelf();
            return null;
        }
        // The agent takes an address, not a name: it is a static program and
        // Android has no resolv.conf for it. So the name is looked up here.
        String address = InetAddress.getByName(server.substring(0, colon)).getHostAddress();
        return Arrays.asList(
            setup.program("labagent"), "connect",
            "--id", id,
            "--server", address + server.substring(colon),
            "--key", setup.key.getPath());
    }

    private Process start(final String name, List<String> command) throws IOException {
        ProcessBuilder pb = new ProcessBuilder(command);
        setup.environment(pb.environment());
        pb.directory(setup.home);
        pb.redirectErrorStream(true);
        final Process process = pb.start();
        log(name, "started");
        Thread reader = new Thread(new Runnable() {
            @Override
            public void run() {
                try (BufferedReader in = new BufferedReader(new InputStreamReader(process.getInputStream()))) {
                    for (String line; (line = in.readLine()) != null; ) log(name, line);
                } catch (IOException e) {
                    // the program went away
                }
                try {
                    log(name, "exited with status " + process.waitFor());
                } catch (InterruptedException e) {
                    // stopping
                }
            }
        }, name + "-log");
        reader.setDaemon(true);
        reader.start();
        return process;
    }

    private static boolean alive(Process p) {
        return p != null && p.isAlive();
    }

    private static void stop(Process p) {
        if (p != null) p.destroy();
    }

    private synchronized void log(String source, String line) {
        if (setup == null) return;
        File file = setup.log;
        if (file.length() > MAX_LOG) {
            File old = new File(file.getPath() + ".old");
            old.delete();
            file.renameTo(old);
        }
        String time = new SimpleDateFormat("MM-dd HH:mm:ss", Locale.US).format(new Date());
        try (FileWriter out = new FileWriter(file, true)) {
            out.write(time + " " + source + ": " + line + "\n");
        } catch (IOException e) {
            // nowhere to report it
        }
    }

    private Notification notification() {
        NotificationManager manager = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
        manager.createNotificationChannel(new NotificationChannel(CHANNEL, "Lab agent", NotificationManager.IMPORTANCE_LOW));
        PendingIntent open = PendingIntent.getActivity(
            this, 0, new Intent(this, MainActivity.class), PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, CHANNEL)
            .setContentTitle("Lab agent is running")
            .setContentText("Connected as " + Setup.prefs(this).getString("id", "?"))
            .setSmallIcon(android.R.drawable.stat_sys_upload_done)
            .setContentIntent(open)
            .setOngoing(true)
            .build();
    }
}

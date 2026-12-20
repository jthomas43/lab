package net.lab.agent;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.PowerManager;
import android.provider.Settings;
import android.text.InputType;
import android.view.View;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

/**
 * The one screen: which lab server to connect to and as what, start and stop,
 * and the end of the log.
 *
 * Everything on it can also be set from a computer, which is how a device is
 * normally enrolled:
 *
 *   adb shell am start -n net.lab.agent/.MainActivity \
 *       --es id pixel5 --es server 192.0.2.10:8443 --es key "$(lab device add pixel5 --kind phone)" --ez start true
 *
 * Extras: id, server, key (strings), start (boolean).
 */
public class MainActivity extends Activity {
    private static final String[] FIELDS = {"id", "server", "key"};
    private static final String[] LABELS = {
        "Device id (as in `lab device add`)",
        "Lab server (HOST:PORT)",
        "This device's key (from `lab device add`)",
    };

    private final EditText[] inputs = new EditText[FIELDS.length];
    private final Handler handler = new Handler();
    private Setup setup;
    private TextView logView;

    private final Runnable refresh = new Runnable() {
        @Override
        public void run() {
            logView.setText(setup.logTail(4000));
            handler.postDelayed(this, 1000);
        }
    };

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setup = new Setup(this);
        SharedPreferences prefs = Setup.prefs(this);

        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (16 * getResources().getDisplayMetrics().density);
        page.setPadding(pad, pad, pad, pad);

        for (int i = 0; i < FIELDS.length; i++) {
            page.addView(label(LABELS[i]));
            inputs[i] = new EditText(this);
            inputs[i].setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                | (FIELDS[i].equals("key") ? InputType.TYPE_TEXT_VARIATION_PASSWORD : 0));
            inputs[i].setText(prefs.getString(FIELDS[i], ""));
            page.addView(inputs[i]);
        }

        LinearLayout buttons = new LinearLayout(this);
        buttons.addView(button("Start", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                save();
                start();
            }
        }));
        buttons.addView(button("Stop", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                startService(new Intent(MainActivity.this, AgentService.class).setAction(AgentService.ACTION_STOP));
            }
        }));
        page.addView(buttons);

        page.addView(label("Log"));
        logView = mono();
        page.addView(logView);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(page);
        setContentView(scroll);

        handleExtras(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleExtras(intent);
    }

    /** Settings passed on the command line (see the class comment). */
    private void handleExtras(Intent intent) {
        boolean changed = false;
        for (int i = 0; i < FIELDS.length; i++) {
            String value = intent.getStringExtra(FIELDS[i]);
            if (value != null) {
                inputs[i].setText(value);
                changed = true;
            }
        }
        if (changed) save();
        if (intent.getBooleanExtra("start", false)) start();
    }

    private void save() {
        SharedPreferences.Editor edit = Setup.prefs(this).edit();
        for (int i = 0; i < FIELDS.length; i++) edit.putString(FIELDS[i], inputs[i].getText().toString().trim());
        edit.commit();
    }

    private void start() {
        // Restart, so changed settings take effect.
        stopService(new Intent(this, AgentService.class));
        startForegroundService(new Intent(this, AgentService.class));

        // Without this exemption Android suspends the app's network access
        // some minutes after the screen goes off.
        PowerManager power = (PowerManager) getSystemService(Context.POWER_SERVICE);
        if (!power.isIgnoringBatteryOptimizations(getPackageName())) {
            try {
                startActivity(new Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS, Uri.parse("package:" + getPackageName())));
            } catch (Exception e) {
                // no such settings screen on this device
            }
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        handler.post(refresh);
    }

    @Override
    protected void onPause() {
        handler.removeCallbacks(refresh);
        super.onPause();
    }

    private TextView label(String text) {
        TextView view = new TextView(this);
        view.setText(text);
        view.setPadding(0, 24, 0, 0);
        return view;
    }

    private TextView mono() {
        TextView view = new TextView(this);
        view.setTypeface(Typeface.MONOSPACE);
        view.setTextSize(11);
        return view;
    }

    private Button button(String text, View.OnClickListener action) {
        Button button = new Button(this);
        button.setText(text);
        button.setOnClickListener(action);
        return button;
    }
}

// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.view.KeyEvent;
import android.view.WindowManager;

/**
 * Dedicated Android task/window for a single iOS app (documentLaunchMode="intoExisting").
 * Boots the minimal iOS runtime if needed, asks idroid-appd to launch/activate the target
 * bundleId, and attaches PanelView + PanelLink + AudioLink.
 */
public final class AppWindowActivity extends Activity {
    static final String EXTRA_BUNDLE_ID = "bundle_id";
    static final String EXTRA_APP_NAME = "app_name";

    private String bundleId;
    private PanelView panel;
    private PanelLink link;
    private AudioLink sound;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (Setup.needed(this)) {
            startActivity(new Intent(this, SetupActivity.class));
            finish();
            return;
        }
        resolveTarget(getIntent());
        if (bundleId == null || bundleId.isEmpty()) {
            finish();
            return;
        }

        BatteryLink.start(this);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 30) getWindow().setDecorFitsSystemWindows(false);
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);

        panel = new PanelView(this);
        link = new PanelLink(panel, this);
        setContentView(panel);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        resolveTarget(intent);
    }

    private void resolveTarget(Intent intent) {
        if (intent == null) return;
        bundleId = intent.getStringExtra(EXTRA_BUNDLE_ID);
        if ((bundleId == null || bundleId.isEmpty()) && intent.getData() != null) {
            Uri data = intent.getData();
            bundleId = data.getHost();
            if (bundleId == null || bundleId.isEmpty()) {
                bundleId = data.getSchemeSpecificPart();
            }
        }
        String appName = intent.getStringExtra(EXTRA_APP_NAME);
        if (appName != null && !appName.isEmpty()) {
            setTitle(appName);
            setTaskDescription(new ActivityManager.TaskDescription(appName));
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (panel == null || bundleId == null || bundleId.isEmpty()) return;
        final PanelLink startLink = link;
        final AudioLink startSound = new AudioLink();
        sound = startSound;
        new Thread(() -> {
            Kernel.State state = Kernel.boot(getApplicationContext());
            int port = Kernel.panelPort;
            if (state != Kernel.State.FAILED && port > 0) {
                startLink.start(port);
                startSound.start(port + 1);
            }
            if (state != Kernel.State.RUNNING) return;
            for (int i = 0; i < 60; i++) {
                if (AppBridge.launch(this, bundleId)) break;
                try {
                    Thread.sleep(500);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return;
                }
            }
        }, "AppWindowBoot-" + bundleId).start();
    }

    @Override
    protected void onStop() {
        if (sound != null) {
            sound.stop();
            sound = null;
        }
        if (link != null) {
            link.stop();
            link = new PanelLink(panel, this);
        }
        super.onStop();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        int usage;
        switch (e.getKeyCode()) {
            case KeyEvent.KEYCODE_VOLUME_UP: usage = PanelLink.USAGE_VOLUME_UP; break;
            case KeyEvent.KEYCODE_VOLUME_DOWN: usage = PanelLink.USAGE_VOLUME_DOWN; break;
            default: return super.dispatchKeyEvent(e);
        }
        if (link != null && e.getRepeatCount() == 0
                && (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP)) {
            link.key(usage, e.getAction() == KeyEvent.ACTION_DOWN);
        }
        return true;
    }
}

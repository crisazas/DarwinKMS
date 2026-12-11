// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Intent;
import android.content.pm.ShortcutInfo;
import android.content.pm.ShortcutManager;
import android.graphics.drawable.Icon;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.text.Editable;
import android.text.TextWatcher;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Waydroid-style Android launcher for installed iOS apps. Tapping an app opens it in its own
 * AppWindowActivity task; long-pressing pins an Android launcher shortcut for that iOS app.
 */
public final class AppLauncherActivity extends Activity {
    private final List<AppBridge.AppEntry> allApps = new ArrayList<>();
    private final List<AppBridge.AppEntry> visibleApps = new ArrayList<>();
    private ArrayAdapter<AppBridge.AppEntry> adapter;
    private TextView status;
    private String query = "";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (Setup.needed(this)) {
            startActivity(new Intent(this, SetupActivity.class));
            finish();
            return;
        }

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(16);
        root.setPadding(pad, pad, pad, pad);

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        TextView title = new TextView(this);
        title.setText(R.string.app_launcher_title);
        title.setTextSize(20);
        header.addView(title, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        Button refresh = new Button(this);
        refresh.setText(R.string.app_launcher_refresh);
        refresh.setOnClickListener(v -> bootAndRefresh());
        header.addView(refresh);
        root.addView(header);

        status = new TextView(this);
        status.setPadding(0, dp(4), 0, dp(8));
        root.addView(status);

        EditText search = new EditText(this);
        search.setHint(R.string.app_launcher_search);
        search.setSingleLine(true);
        search.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) { }
            @Override public void onTextChanged(CharSequence s, int start, int before, int count) {
                query = s == null ? "" : s.toString().trim().toLowerCase(Locale.ROOT);
                applyFilter();
            }
            @Override public void afterTextChanged(Editable s) { }
        });
        root.addView(search);

        ListView list = new ListView(this);
        adapter = new ArrayAdapter<AppBridge.AppEntry>(this, android.R.layout.simple_list_item_2, android.R.id.text1, visibleApps) {
            @Override
            public View getView(int position, View convertView, ViewGroup parent) {
                View row = super.getView(position, convertView, parent);
                AppBridge.AppEntry item = visibleApps.get(position);
                ((TextView) row.findViewById(android.R.id.text1)).setText(item.name);
                ((TextView) row.findViewById(android.R.id.text2)).setText(item.bundleId + " · " + item.type);
                return row;
            }
        };
        list.setAdapter(adapter);
        list.setOnItemClickListener((p, v, pos, id) -> openApp(visibleApps.get(pos)));
        list.setOnItemLongClickListener((p, v, pos, id) -> {
            pinShortcut(visibleApps.get(pos));
            return true;
        });
        root.addView(list, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        setContentView(root);
        loadLocalCatalog();
    }

    private void loadLocalCatalog() {
        List<AppBridge.AppEntry> entries = AppBridge.readCatalog(this);
        allApps.clear();
        allApps.addAll(entries);
        applyFilter();
        status.setText(entries.isEmpty()
                ? getString(R.string.app_launcher_empty)
                : getString(R.string.app_launcher_count, entries.size()));
    }

    private void applyFilter() {
        visibleApps.clear();
        for (AppBridge.AppEntry e : allApps) {
            if (query.isEmpty()
                    || e.name.toLowerCase(Locale.ROOT).contains(query)
                    || e.bundleId.toLowerCase(Locale.ROOT).contains(query)) {
                visibleApps.add(e);
            }
        }
        if (adapter != null) adapter.notifyDataSetChanged();
    }

    private void bootAndRefresh() {
        status.setText(R.string.app_launcher_refreshing);
        new Thread(() -> {
            Kernel.State state = Kernel.boot(this);
            if (state != Kernel.State.RUNNING) {
                runOnUiThread(() -> status.setText(R.string.app_launcher_boot_failed));
                return;
            }
            for (int i = 0; i < 60; i++) {
                if (AppBridge.refreshCatalog(this)) break;
                try {
                    Thread.sleep(500);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return;
                }
            }
            runOnUiThread(this::loadLocalCatalog);
        }, "AppLauncherRefresh").start();
    }

    private void openApp(AppBridge.AppEntry app) {
        Intent i = new Intent(this, AppWindowActivity.class);
        i.setAction(Intent.ACTION_VIEW);
        i.setData(Uri.parse("idroid-app://" + app.bundleId));
        i.putExtra(AppWindowActivity.EXTRA_BUNDLE_ID, app.bundleId);
        i.putExtra(AppWindowActivity.EXTRA_APP_NAME, app.name);
        startActivity(i);
    }

    private void pinShortcut(AppBridge.AppEntry app) {
        if (Build.VERSION.SDK_INT < 26) return;
        ShortcutManager sm = getSystemService(ShortcutManager.class);
        if (sm == null || !sm.isRequestPinShortcutSupported()) {
            Toast.makeText(this, R.string.app_launcher_pin_unsupported, Toast.LENGTH_SHORT).show();
            return;
        }
        Intent intent = new Intent(this, AppWindowActivity.class);
        intent.setAction(Intent.ACTION_VIEW);
        intent.setData(Uri.parse("idroid-app://" + app.bundleId));
        intent.putExtra(AppWindowActivity.EXTRA_BUNDLE_ID, app.bundleId);
        intent.putExtra(AppWindowActivity.EXTRA_APP_NAME, app.name);

        ShortcutInfo info = new ShortcutInfo.Builder(this, "ios-" + app.bundleId)
                .setShortLabel(app.name)
                .setLongLabel(app.name)
                .setIcon(Icon.createWithResource(this, R.mipmap.ic_launcher))
                .setIntent(intent)
                .build();
        sm.requestPinShortcut(info, null);
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}

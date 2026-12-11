// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * Host-side bridge to guest/appd (idroid-appd): reads the exported iOS app catalog
 * (/private/var/idroid/apps.json) and sends LAUNCH / LIST / TERMINATE commands over
 * /private/var/idroid/appd.sock.
 */
final class AppBridge {
    private static final String TAG = "iDroid";

    static final class AppEntry {
        final String bundleId;
        final String name;
        final String type;
        final String bundlePath;

        AppEntry(String bundleId, String name, String type, String bundlePath) {
            this.bundleId = bundleId;
            this.name = name;
            this.type = type;
            this.bundlePath = bundlePath;
        }
    }

    private AppBridge() { }

    static boolean isAppModeEnabled(Context c) {
        return new File(Kernel.home(c), "app-mode").exists();
    }

    static File catalogFile(Context c) {
        return new File(Kernel.home(c), "root/private/var/idroid/apps.json");
    }

    static File socketFile(Context c) {
        return new File(Kernel.home(c), "root/private/var/idroid/appd.sock");
    }

    static List<AppEntry> readCatalog(Context c) {
        List<AppEntry> out = new ArrayList<>();
        File f = catalogFile(c);
        if (!f.isFile()) return out;
        try (FileInputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[(int) Math.min(f.length(), 4 * 1024 * 1024)];
            int read = 0;
            while (read < buf.length) {
                int n = in.read(buf, read, buf.length - read);
                if (n <= 0) break;
                read += n;
            }
            JSONArray arr = new JSONArray(new String(buf, 0, read, StandardCharsets.UTF_8));
            for (int i = 0; i < arr.length(); i++) {
                JSONObject o = arr.optJSONObject(i);
                if (o == null) continue;
                String bid = o.optString("bundleId", "");
                if (bid.isEmpty()) continue;
                out.add(new AppEntry(
                        bid,
                        o.optString("name", bid),
                        o.optString("type", ""),
                        o.optString("bundlePath", "")));
            }
        } catch (Exception e) {
            Log.w(TAG, "AppBridge.readCatalog failed", e);
        }
        return out;
    }

    static String sendCommand(Context c, String command) {
        File sock = socketFile(c);
        if (!sock.exists()) return "ERR appd socket missing";
        try (LocalSocket ls = new LocalSocket()) {
            ls.connect(new LocalSocketAddress(sock.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            ls.setSoTimeout(10_000);
            OutputStream os = ls.getOutputStream();
            os.write((command + "\n").getBytes(StandardCharsets.UTF_8));
            os.flush();
            BufferedReader br = new BufferedReader(new InputStreamReader(ls.getInputStream(), StandardCharsets.UTF_8));
            String line = br.readLine();
            return line != null ? line : "ERR empty reply";
        } catch (IOException e) {
            return "ERR " + e.getMessage();
        }
    }

    static boolean refreshCatalog(Context c) {
        return sendCommand(c, "LIST").startsWith("OK");
    }

    static boolean launch(Context c, String bundleId) {
        String res = sendCommand(c, "LAUNCH " + bundleId);
        if (!res.startsWith("OK")) {
            Log.w(TAG, "AppBridge.launch(" + bundleId + "): " + res);
            return false;
        }
        return true;
    }

    static boolean terminate(Context c, String bundleId) {
        return sendCommand(c, "TERMINATE " + bundleId).startsWith("OK");
    }
}

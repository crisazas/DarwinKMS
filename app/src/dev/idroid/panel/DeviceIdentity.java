// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Reads and resets the per-installation device identity persisted by ikernel / fwprep at
 * {@code <root>/private/var/db/idroid/device-identity}. All guest-root filesystem operations
 * reject symlinks on every path component so a guest-controlled link cannot redirect reads or
 * deletions outside the guest root.
 */
final class DeviceIdentity {
    static final String[] DATA_DIR_COMPONENTS = {"private", "var"};
    static final String[] DIR_COMPONENTS = {"private", "var", "db", "idroid"};
    static final String FILE_NAME = "device-identity";
    static final String APPLIED_MARKER = "device-identity.applied";
    private static final int MAX_BYTES = 4096;

    static final class Info {
        final String serial;
        final String mlb;
        final String uuid;
        final String ecid;
        final String macWifi;
        final String macBt;
        final String macEth;

        Info(String serial, String mlb, String uuid, String ecid,
             String macWifi, String macBt, String macEth) {
            this.serial = serial;
            this.mlb = mlb;
            this.uuid = uuid;
            this.ecid = ecid;
            this.macWifi = macWifi;
            this.macBt = macBt;
            this.macEth = macEth;
        }
    }

    private DeviceIdentity() {
    }

    /** Parses the key=value identity format written by kernel/device_id.cpp and tools/fwprep. */
    static Info parse(String text) {
        if (text == null) return null;
        String serial = null, mlb = null, uuid = null, ecid = null;
        String macWifi = null, macBt = null, macEth = null;

        int start = 0;
        int len = text.length();
        while (start < len) {
            int nl = text.indexOf('\n', start);
            int end = nl < 0 ? len : nl;
            String line = text.substring(start, end).trim();
            start = nl < 0 ? len : nl + 1;
            if (line.isEmpty() || line.charAt(0) == '#') continue;
            int eq = line.indexOf('=');
            if (eq < 0) continue;
            String key = line.substring(0, eq).trim();
            String val = line.substring(eq + 1).trim();
            switch (key) {
                case "serial":
                    serial = parseCode(val);
                    if (serial == null) return null;
                    break;
                case "mlb":
                    mlb = parseCode(val);
                    if (mlb == null) return null;
                    break;
                case "uuid":
                    uuid = parseUuid(val);
                    if (uuid == null) return null;
                    break;
                case "ecid":
                    ecid = parseEcid(val);
                    if (ecid == null) return null;
                    break;
                case "mac_wifi":
                    macWifi = parseMac(val);
                    if (macWifi == null) return null;
                    break;
                case "mac_bt":
                    macBt = parseMac(val);
                    if (macBt == null) return null;
                    break;
                case "mac_eth":
                    macEth = parseMac(val);
                    if (macEth == null) return null;
                    break;
                default:
                    break;
            }
        }
        if (serial == null || mlb == null || uuid == null || ecid == null
                || macWifi == null || macBt == null || macEth == null) {
            return null;
        }
        return new Info(serial, mlb, uuid, ecid, macWifi, macBt, macEth);
    }

    /**
     * True when {@code root} contains a real {@code private/var} directory (matching
     * {@code kernel/device_id.cpp}'s Data-volume eligibility check).
     */
    static boolean hasDataVolume(File root) {
        return walkExistingDirs(root, DATA_DIR_COMPONENTS) != null;
    }

    /**
     * True when {@code <root>/private/var/db/idroid/device-identity} exists (even if malformed),
     * walking only real non-symlinked directories.
     */
    static boolean hasIdentityFile(File root) {
        Path dir = walkExistingDirs(root, DIR_COMPONENTS);
        return dir != null && Files.exists(dir.resolve(FILE_NAME), LinkOption.NOFOLLOW_LINKS);
    }

    /**
     * Reads the persisted identity from {@code root}, or returns {@code null} if missing,
     * symlinked, unreadable, oversized, or malformed.
     */
    static Info read(File root) {
        Path dir = walkExistingDirs(root, DIR_COMPONENTS);
        if (dir == null) return null;
        Path target = dir.resolve(FILE_NAME);
        if (!Files.isRegularFile(target, LinkOption.NOFOLLOW_LINKS)) return null;
        try (InputStream in = Files.newInputStream(target, LinkOption.NOFOLLOW_LINKS)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream(256);
            byte[] buf = new byte[512];
            int total = 0;
            int n;
            while ((n = in.read(buf)) >= 0) {
                if (n == 0) continue;
                total += n;
                if (total > MAX_BYTES) return null;
                out.write(buf, 0, n);
            }
            if (total == 0) return null;
            return parse(new String(out.toByteArray(), StandardCharsets.UTF_8));
        } catch (IOException e) {
            return null;
        }
    }

    /**
     * Removes the persisted device identity and any manual serial override under {@code home}
     * so ikernel generates a fresh per-installation identity on the next boot. Validates every
     * existing path component before deleting anything so a refused symlink never leaves a
     * partial reset. Leaves the guest's Data files, installed apps, and Keychain untouched.
     */
    static void reset(File home) throws IOException {
        if (home == null) throw new IOException("missing device home");
        Path homePath = home.toPath();
        List<Path> toDelete = new ArrayList<>(4);

        Path root = homePath.resolve("root");
        if (Files.exists(root, LinkOption.NOFOLLOW_LINKS)) {
            if (!Files.isDirectory(root, LinkOption.NOFOLLOW_LINKS)) {
                throw new IOException("refusing non-directory guest root");
            }
            Path cur = root;
            boolean exists = true;
            for (String comp : DIR_COMPONENTS) {
                cur = cur.resolve(comp);
                if (!Files.exists(cur, LinkOption.NOFOLLOW_LINKS)) {
                    exists = false;
                    break;
                }
                if (!Files.isDirectory(cur, LinkOption.NOFOLLOW_LINKS)) {
                    throw new IOException("refusing non-directory path component: " + comp);
                }
            }
            if (exists) {
                collectRegularIfExists(cur.resolve(FILE_NAME), toDelete);
            }
        }
        collectRegularIfExists(homePath.resolve(APPLIED_MARKER), toDelete);
        collectRegularIfExists(homePath.resolve("serial"), toDelete);
        collectRegularIfExists(homePath.resolve("serial.applied"), toDelete);

        for (Path p : toDelete) {
            Files.deleteIfExists(p);
        }
    }

    private static Path walkExistingDirs(File root, String[] components) {
        if (root == null) return null;
        Path cur = root.toPath();
        if (!Files.isDirectory(cur, LinkOption.NOFOLLOW_LINKS)) return null;
        for (String comp : components) {
            cur = cur.resolve(comp);
            if (!Files.isDirectory(cur, LinkOption.NOFOLLOW_LINKS)) return null;
        }
        return cur;
    }

    private static void collectRegularIfExists(Path p, List<Path> out) throws IOException {
        if (!Files.exists(p, LinkOption.NOFOLLOW_LINKS)) return;
        if (!Files.isRegularFile(p, LinkOption.NOFOLLOW_LINKS)) {
            throw new IOException("refusing non-regular " + p.getFileName());
        }
        out.add(p);
    }

    private static String parseCode(String val) {
        int n = val.length();
        if (n == 0 || n > 32) return null;
        char[] out = new char[n];
        for (int i = 0; i < n; i++) {
            char c = val.charAt(i);
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) {
                out[i] = c;
            } else if (c >= 'a' && c <= 'z') {
                out[i] = (char) (c - 'a' + 'A');
            } else {
                return null;
            }
        }
        return new String(out);
    }

    private static String parseUuid(String val) {
        if (val.length() != 36) return null;
        char[] out = new char[36];
        boolean allZero = true;
        for (int i = 0; i < 36; i++) {
            char c = val.charAt(i);
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                if (c != '-') return null;
                out[i] = '-';
            } else {
                int h = hexVal(c);
                if (h < 0) return null;
                if (h != 0) allZero = false;
                out[i] = Character.toUpperCase(c);
            }
        }
        if (allZero) return null;
        return new String(out);
    }

    private static String parseEcid(String val) {
        String s = val;
        if (s.length() >= 2 && s.charAt(0) == '0' && (s.charAt(1) == 'x' || s.charAt(1) == 'X')) {
            s = s.substring(2);
        }
        if (s.isEmpty() || s.length() > 16) return null;
        long acc = 0;
        for (int i = 0; i < s.length(); i++) {
            int h = hexVal(s.charAt(i));
            if (h < 0) return null;
            acc = (acc << 4) | h;
        }
        if (acc == 0) return null;
        return String.format(Locale.US, "%016X", acc);
    }

    private static String parseMac(String val) {
        if (val.length() != 17) return null;
        int[] bytes = new int[6];
        boolean allZero = true;
        for (int i = 0; i < 6; i++) {
            if (i > 0 && val.charAt(i * 3 - 1) != ':') return null;
            int hi = hexVal(val.charAt(i * 3));
            int lo = hexVal(val.charAt(i * 3 + 1));
            if (hi < 0 || lo < 0) return null;
            bytes[i] = (hi << 4) | lo;
            if (bytes[i] != 0) allZero = false;
        }
        if (allZero || (bytes[0] & 0x01) != 0) return null;
        return String.format(Locale.US, "%02X:%02X:%02X:%02X:%02X:%02X",
                bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]);
    }

    private static int hexVal(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    }
}

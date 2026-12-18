// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

public class DeviceIdentityTest {
    private static final String SAMPLE =
            "serial=g7k3m9q2r5t8\n"
            + "mlb=c02ab12cd34ef56gh\n"
            + "uuid=12345678-9abc-4def-8123-456789abcdef\n"
            + "ecid=0x00001234abcd5678\n"
            + "mac_wifi=02:aa:bb:cc:dd:ee\n"
            + "mac_bt=02:aa:bb:cc:dd:ef\n"
            + "mac_eth=02:aa:bb:cc:dd:f0\n";

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void deleteTree(Path dir) throws IOException {
        if (!Files.exists(dir)) return;
        try (java.util.stream.Stream<Path> walk = Files.walk(dir)) {
            java.util.List<Path> paths = new java.util.ArrayList<>();
            walk.forEach(paths::add);
            for (int i = paths.size() - 1; i >= 0; i--) {
                Files.deleteIfExists(paths.get(i));
            }
        }
    }

    public static void main(String[] args) throws IOException {
        // Parsing and normalization
        DeviceIdentity.Info info = DeviceIdentity.parse("# comment\n\n" + SAMPLE);
        check(info != null, "valid identity parses");
        check("G7K3M9Q2R5T8".equals(info.serial), "serial normalized: " + info.serial);
        check("C02AB12CD34EF56GH".equals(info.mlb), "mlb normalized: " + info.mlb);
        check("12345678-9ABC-4DEF-8123-456789ABCDEF".equals(info.uuid), "uuid normalized");
        check("00001234ABCD5678".equals(info.ecid), "ecid normalized: " + info.ecid);
        check("02:AA:BB:CC:DD:EE".equals(info.macWifi), "mac_wifi normalized");
        check("02:AA:BB:CC:DD:EF".equals(info.macBt), "mac_bt normalized");
        check("02:AA:BB:CC:DD:F0".equals(info.macEth), "mac_eth normalized");

        // Reject malformed inputs (matching kernel/device_id.cpp and tools/fwprep/device_identity.go)
        check(DeviceIdentity.parse(null) == null, "null rejected");
        check(DeviceIdentity.parse("serial=ABC\n") == null, "incomplete rejected");
        check(DeviceIdentity.parse(SAMPLE.replace("0x00001234abcd5678", "0")) == null, "zero ecid rejected");
        check(DeviceIdentity.parse(SAMPLE.replace("12345678-9abc-4def-8123-456789abcdef",
                "00000000-0000-0000-0000-000000000000")) == null, "all-zero uuid rejected");
        check(DeviceIdentity.parse(SAMPLE.replace("02:aa:bb:cc:dd:ee", "03:aa:bb:cc:dd:ee")) == null,
                "multicast mac rejected");
        check(DeviceIdentity.parse(SAMPLE.replace("02:aa:bb:cc:dd:ee", "00:00:00:00:00:00")) == null,
                "zero mac rejected");
        check(DeviceIdentity.parse(SAMPLE.replace("12345678-9abc-4def-8123-456789abcdef", "not-a-uuid")) == null,
                "bad uuid rejected");
        check(DeviceIdentity.parse(SAMPLE.replace("g7k3m9q2r5t8", "BAD-SERIAL")) == null,
                "non-alphanumeric serial rejected");

        Path tmp = Files.createTempDirectory("device-identity-test");
        try {
            // Bare root without private/var reports no Data volume
            Path bareRoot = tmp.resolve("bare-root");
            Files.createDirectories(bareRoot);
            check(!DeviceIdentity.hasDataVolume(bareRoot.toFile()), "bare root has no Data volume");
            check(!DeviceIdentity.hasIdentityFile(bareRoot.toFile()), "bare root has no identity file");

            // Read + reset normal installation
            Path home = tmp.resolve("home");
            Path root = home.resolve("root");
            Path idDir = root.resolve("private/var/db/idroid");
            Files.createDirectories(idDir);
            Path idFile = idDir.resolve("device-identity");
            Files.write(idFile, SAMPLE.getBytes(StandardCharsets.UTF_8));
            Files.write(home.resolve("device-identity.applied"), "old\n".getBytes(StandardCharsets.UTF_8));
            Files.write(home.resolve("serial"), "CUSTOM123456\n".getBytes(StandardCharsets.UTF_8));
            Files.write(home.resolve("serial.applied"), "CUSTOM123456\n".getBytes(StandardCharsets.UTF_8));
            // Keep sibling files untouched (e.g. Keychain or user data)
            Path keep = root.resolve("private/var/db/idroid/keep.txt");
            Files.write(keep, "keep".getBytes(StandardCharsets.UTF_8));

            check(DeviceIdentity.hasDataVolume(root.toFile()), "root with private/var has Data volume");
            check(DeviceIdentity.hasIdentityFile(root.toFile()), "identity file detected");
            DeviceIdentity.Info loaded = DeviceIdentity.read(root.toFile());
            check(loaded != null && "G7K3M9Q2R5T8".equals(loaded.serial), "read persisted identity");

            // Oversized file (>4096 bytes) is rejected safely
            byte[] huge = new byte[4097];
            java.util.Arrays.fill(huge, (byte) ' ');
            Files.write(idFile, huge);
            check(DeviceIdentity.read(root.toFile()) == null, "oversized identity file rejected");
            check(DeviceIdentity.hasIdentityFile(root.toFile()), "oversized identity file still detected");
            Files.write(idFile, SAMPLE.getBytes(StandardCharsets.UTF_8));

            DeviceIdentity.reset(home.toFile());
            check(!Files.exists(idFile), "device-identity deleted");
            check(!Files.exists(home.resolve("device-identity.applied")), "applied marker deleted");
            check(!Files.exists(home.resolve("serial")), "custom serial cleared");
            check(!Files.exists(home.resolve("serial.applied")), "serial.applied cleared");
            check(Files.exists(keep), "unrelated files preserved");
            check(DeviceIdentity.hasDataVolume(root.toFile()), "Data volume remains after reset");
            check(!DeviceIdentity.hasIdentityFile(root.toFile()), "identity file absent after reset");
            check(DeviceIdentity.read(root.toFile()) == null, "read returns null after reset");

            // Idempotent when already absent
            DeviceIdentity.reset(home.toFile());

            // Preflight atomicity: symlinked serial prevents partial deletion of device-identity
            Files.write(idFile, SAMPLE.getBytes(StandardCharsets.UTF_8));
            Path outsideSerial = tmp.resolve("outside-serial");
            Files.write(outsideSerial, "OUTSIDE12345\n".getBytes(StandardCharsets.UTF_8));
            Files.createSymbolicLink(home.resolve("serial"), outsideSerial);
            boolean refusedSerial = false;
            try {
                DeviceIdentity.reset(home.toFile());
            } catch (IOException expected) {
                refusedSerial = true;
            }
            check(refusedSerial, "reset refuses symlinked serial file");
            check(Files.exists(idFile), "preflight keeps device-identity intact when serial is symlinked");
            check(Files.exists(outsideSerial), "outside serial target untouched");
            Files.delete(home.resolve("serial"));
            Files.delete(idFile);

            // Symlink escape protection on file and directory
            Path outside = tmp.resolve("outside-secret");
            Files.write(outside, SAMPLE.getBytes(StandardCharsets.UTF_8));
            Files.createSymbolicLink(idFile, outside);
            check(DeviceIdentity.read(root.toFile()) == null, "read ignores symlinked identity file");
            boolean refusedFile = false;
            try {
                DeviceIdentity.reset(home.toFile());
            } catch (IOException expected) {
                refusedFile = true;
            }
            check(refusedFile, "reset refuses symlinked identity file");
            check(Files.exists(outside), "outside target untouched on file symlink");
            Files.delete(idFile);

            Path home2 = tmp.resolve("home2");
            Path root2 = home2.resolve("root");
            Path dbDir = root2.resolve("private/var/db");
            Files.createDirectories(dbDir);
            Path outsideDir = tmp.resolve("outside-dir");
            Files.createDirectories(outsideDir);
            Path outsideId = outsideDir.resolve("device-identity");
            Files.write(outsideId, SAMPLE.getBytes(StandardCharsets.UTF_8));
            Files.createSymbolicLink(dbDir.resolve("idroid"), outsideDir);
            check(DeviceIdentity.read(root2.toFile()) == null, "read ignores symlinked parent dir");
            boolean refusedDir = false;
            try {
                DeviceIdentity.reset(home2.toFile());
            } catch (IOException expected) {
                refusedDir = true;
            }
            check(refusedDir, "reset refuses symlinked parent dir");
            check(Files.exists(outsideId), "outside target untouched on dir symlink");
        } finally {
            deleteTree(tmp);
        }
    }
}

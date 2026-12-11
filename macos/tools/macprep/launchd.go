// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"github.com/blacktop/go-plist"
)

// Core macOS CLI daemons kept active in -mode cli.
var cliKeepLabels = map[string]bool{
	"com.apple.logd":                  true,
	"com.apple.notifyd":               true,
	"com.apple.cfprefsd.xpc.daemon":   true,
	"com.apple.distnoted.xpc.daemon":  true,
	"com.apple.opendirectoryd":        true,
	"com.apple.syslogd":               true,
	"com.apple.configd":               true,
	"com.apple.diskarbitrationd":      true,
	"com.apple.securityd":             true,
	"com.apple.trustd":                true,
	"com.apple.runningboardd":         true,
	"com.apple.usermanagerd":          true,
	"dev.darwinkms.macos-shell":       true,
}

// Additional GUI daemons kept active in -mode gui.
var guiKeepLabels = map[string]bool{
	"com.apple.WindowServer":                    true,
	"com.apple.hidd":                            true,
	"com.apple.logind":                          true,
	"com.apple.loginwindow":                     true,
	"com.apple.audio.coreaudiod":                true,
	"com.apple.UserEventAgent-System":           true,
	"com.apple.lsd":                             true,
	"com.apple.iconservices.iconservicesagent":  true,
	"com.apple.iconservices.iconservicesd":      true,
}

// Daemons always pruned (missing hardware, crash-looping, or telemetry).
var macDisabledLabels = map[string]bool{
	"com.apple.DumpPanic":                     true,
	"com.apple.DumpPanicRecoveryOS":           true,
	"com.apple.watchdogd":                     true,
	"com.apple.fairplayd":                     true,
	"com.apple.AppleQEMUGuestAgent":           true,
	"com.apple.analyticsd":                    true,
	"com.apple.osanalytics.osanalyticshelper": true,
	"com.apple.systemstats.daily":             true,
	"com.apple.systemstats.analysis":          true,
	"com.apple.softwareupdated":               true,
	"com.apple.mobileassetd":                  true,
	"com.apple.wifid":                         true,
	"com.apple.wifiFirmwareLoader":            true,
	"com.apple.bluetoothd":                    true,
	"com.apple.CommCenter":                    true,
	"com.apple.locationd":                     true,
	"com.apple.cloudd":                        true,
	"com.apple.apsd":                          true,
	"com.apple.backupd":                       true,
	"com.apple.homed":                         true,
	"com.apple.spotlightknowledged":           true,
	"com.apple.mds":                           true,
	"com.apple.mds_stores":                    true,
	"com.apple.mds_spindump":                  true,
	"com.apple.scsid":                         true,
	"com.apple.IOMFB_bics_daemon":             true,
	"com.apple.thermalmonitord":               true,
	"com.apple.peakpowermanagerd":             true,
	"com.apple.corebrightnessd":               true,
	"com.apple.corerepaird":                   true,
	"com.apple.remoted":                       true,
	"com.apple.CSCSupportd":                   true,
	"com.apple.clocksyncd":                    true,
	"com.apple.powerd":                        true, // deadlocks with opendirectoryd at boot without IOPM
	"com.apple.AppSSODaemon":                  true, // enterprise Platform SSO crashes on startup and stalls LoginUIKit
	"com.apple.AppSSOAgent.login":             true,
	"com.apple.timed":                         true, // crash-loops without NTP/RTC hardware service
	"com.apple.colorsyncd":                    true, // crash-loops and blocks WindowServer ColorSync XPC workers
	"com.apple.mobileactivationd":             true, // crash-loops without SEP/activation hardware
	"com.apple.AMPDeviceDiscoveryAgent":       true, // crash-loops: missing optional MobileDevice.framework
	"com.apple.Siri.agent":                    true, // crash-loops without Siri audio/voice assets
	"com.apple.sirittsd":                      true, // crash-loops without Siri TTS assets
	"com.apple.SiriTTSTrainingAgent":          true,
}

func jobProgram(job map[string]any) string {
	if p, ok := job["Program"].(string); ok && p != "" {
		return p
	}
	if args, ok := job["ProgramArguments"].([]any); ok && len(args) > 0 {
		if s, ok := args[0].(string); ok {
			return s
		}
	}
	return ""
}

func pruneLaunchdCmd(args []string) error {
	fl := flag.NewFlagSet("prune-launchd", flag.ExitOnError)
	mode := fl.String("mode", "cli", "profile: cli or gui")
	probeCmd := fl.String("probe-cmd", "", "optional RunAtLoad /bin/dash -c command job injected as dev.darwinkms.macos-probe")
	disableCSV := fl.String("disable", "", "optional comma-separated extra labels to disable")
	_ = fl.Parse(args)
	if fl.NArg() != 1 {
		usage()
	}
	extraDisable := map[string]bool{}
	for _, s := range strings.Split(*disableCSV, ",") {
		if s = strings.TrimSpace(s); s != "" {
			extraDisable[s] = true
		}
	}
	root := fl.Arg(0)
	xpcDir := filepath.Join(root, "System/Library/xpc")
	cachePath := filepath.Join(xpcDir, "launchd.plist")
	origPath := cachePath + ".orig"

	if _, err := os.Stat(origPath); os.IsNotExist(err) {
		raw, err := os.ReadFile(cachePath)
		if err != nil {
			return fmt.Errorf("read %s: %w", cachePath, err)
		}
		if err := os.WriteFile(origPath, raw, 0o644); err != nil {
			return fmt.Errorf("backup launchd.plist.orig: %w", err)
		}
	}
	raw, err := os.ReadFile(origPath)
	if err != nil {
		return fmt.Errorf("read %s: %w", origPath, err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return fmt.Errorf("unmarshal launchd.plist: %w", err)
	}

	kept, onDemand, removed := 0, 0, 0
	if lds, ok := doc["LaunchDaemons"].(map[string]any); ok {
		for key, rawJob := range lds {
			job, ok := rawJob.(map[string]any)
			if !ok {
				continue
			}
			label, _ := job["Label"].(string)
			prog := jobProgram(job)

			// In cli mode drop all LaunchAgents/LaunchAngels and any job whose executable is absent from root.
			if *mode == "cli" && (strings.Contains(key, "/LaunchAgents/") || strings.Contains(key, "/LaunchAngels/")) {
				delete(lds, key)
				removed++
				continue
			}
			if macDisabledLabels[label] || extraDisable[label] {
				delete(lds, key)
				removed++
				continue
			}
			if prog != "" {
				if _, err := os.Stat(filepath.Join(root, strings.TrimPrefix(prog, "/"))); err != nil {
					delete(lds, key)
					removed++
					continue
				}
			}

			if cliKeepLabels[label] || (*mode == "gui" && guiKeepLabels[label]) {
				// Ensure at least one job subscribes to com.apple.notifyd.matching so
				// launchd creates the event stream that notifyd's xpc_event_publisher_create requires.
				if label == "com.apple.syslogd" {
					le, _ := job["LaunchEvents"].(map[string]any)
					if le == nil {
						le = map[string]any{}
						job["LaunchEvents"] = le
					}
					if _, exists := le["com.apple.notifyd.matching"]; !exists {
						le["com.apple.notifyd.matching"] = map[string]any{
							"dev.darwinkms.notifyd.keep": map[string]any{
								"Notification": "dev.darwinkms.notifyd.keep",
							},
						}
					}
				}
				kept++
				continue
			}
			// Non-core daemons: drop eager startup, keep MachServices for on-demand activation.
			delete(job, "RunAtLoad")
			delete(job, "KeepAlive")
			delete(job, "LaunchEvents")
			onDemand++
		}

		if *mode == "gui" {
			lds["/System/Library/LaunchDaemons/com.darwinkms.display.plist"] = map[string]any{
				"Label": "com.darwinkms.display",
				"ProgramArguments": []any{
					"/usr/bin/ruby",
					"/Library/Application Support/DarwinKMS/desktop-init.rb",
					"--daemon",
				},
				"UserName":          "root",
				"RunAtLoad":         true,
				"StandardOutPath":   "/dev/null",
				"StandardErrorPath": "/dev/null",
			}
		}

		if *probeCmd != "" {
			lds["/System/Library/LaunchDaemons/dev.darwinkms.macos-probe.plist"] = map[string]any{
				"Label":             "dev.darwinkms.macos-probe",
				"ProgramArguments":  []any{"/bin/dash", "-c", *probeCmd},
				"UserName":          "root",
				"RunAtLoad":         true,
				"StandardOutPath":   "/tmp/macos-probe.out",
				"StandardErrorPath": "/tmp/macos-probe.err",
			}
		}
	}

	if *mode == "cli" {
		if appex, ok := doc["AppExtensions"].(map[string]any); ok {
			for k := range appex {
				delete(appex, k)
			}
		}
	}

	out, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return fmt.Errorf("marshal launchd.plist: %w", err)
	}
	tmp := cachePath + ".tmp"
	if err := os.WriteFile(tmp, out, 0o644); err != nil {
		return err
	}
	if err := os.Rename(tmp, cachePath); err != nil {
		_ = os.Remove(tmp)
		return err
	}

	// Sync /System/Library/LaunchDaemons on disk because macOS launchd also scans it directly.
	ldDir := filepath.Join(root, "System/Library/LaunchDaemons")
	ldOrig := ldDir + ".orig"
	if _, err := os.Stat(ldOrig); os.IsNotExist(err) {
		if info, err := os.Stat(ldDir); err == nil && info.IsDir() {
			if err := os.Rename(ldDir, ldOrig); err != nil {
				return fmt.Errorf("backup LaunchDaemons: %w", err)
			}
		}
	}
	if err := os.RemoveAll(ldDir); err != nil {
		return err
	}
	if err := os.MkdirAll(ldDir, 0o755); err != nil {
		return err
	}
	_ = os.Chmod(ldDir, 0o755)
	written := 0
	if lds, ok := doc["LaunchDaemons"].(map[string]any); ok {
		for key, rawJob := range lds {
			if !strings.HasPrefix(key, "/System/Library/LaunchDaemons/") {
				continue
			}
			b, err := plist.Marshal(rawJob, plist.XMLFormat)
			if err != nil {
				continue
			}
			dst := filepath.Join(ldDir, filepath.Base(key))
			if err := os.WriteFile(dst, b, 0o644); err != nil {
				return err
			}
			_ = os.Chmod(dst, 0o644)
			written++
		}
	}
	// Also disable known crash-looping LaunchAgents (move aside into LaunchAgents.disabled).
	laDir := filepath.Join(root, "System/Library/LaunchAgents")
	laDis := laDir + ".disabled"
	disabledAgents := 0
	for label := range macDisabledLabels {
		src := filepath.Join(laDir, label+".plist")
		if _, err := os.Stat(src); err == nil {
			_ = os.MkdirAll(laDis, 0o755)
			if err := os.Rename(src, filepath.Join(laDis, label+".plist")); err == nil {
				disabledAgents++
			}
		}
	}
	fmt.Printf("pruned launchd.plist (mode=%s): core=%d on_demand=%d removed=%d synced_plists=%d disabled_agents=%d\n",
		*mode, kept, onDemand, removed, written, disabledAgents)
	return nil
}

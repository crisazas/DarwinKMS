// SPDX-License-Identifier: GPL-3.0-or-later

// macprep prepares a macOS ARM64 firmware rootfs for DarwinKMS / ikernel.
//
// Subcommands:
//
//	macprep ls IMAGE [PATH]
//	macprep extract [-skip PREFIX,...] IMAGE DEST [PATH]
//	macprep inspect-dt DEVICETREE.im4p
//	macprep inspect-cache CACHE_DIR
//	macprep cache [-ldar] CACHE_DIR
//	macprep registry DEVICETREE.im4p OUT.bin
//	macprep layout ROOT
package main

import (
	"fmt"
	"os"
)

func main() {
	if len(os.Args) < 2 {
		usage()
	}
	var err error
	switch os.Args[1] {
	case "ls":
		err = lsCmd(os.Args[2:])
	case "extract":
		err = extractCmd(os.Args[2:])
	case "inspect-dt":
		err = inspectDTCmd(os.Args[2:])
	case "inspect-cache":
		err = inspectCacheCmd(os.Args[2:])
	case "cache":
		err = cacheCmd(os.Args[2:])
	case "registry":
		err = registryCmd(os.Args[2:])
	case "layout":
		err = layoutCmd(os.Args[2:])
	case "prune-launchd":
		err = pruneLaunchdCmd(os.Args[2:])
	default:
		usage()
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "macprep:", err)
		os.Exit(1)
	}
}

func usage() {
	fmt.Fprintln(os.Stderr, `usage: macprep ls IMAGE [PATH]
       macprep extract [-skip PREFIX,...] IMAGE DEST [PATH]
       macprep inspect-dt DEVICETREE.im4p
       macprep inspect-cache CACHE_DIR
       macprep cache [-ldar] CACHE_DIR
       macprep registry DEVICETREE.im4p OUT.bin
       macprep layout ROOT
       macprep prune-launchd [-mode cli|gui] [-probe-cmd CMD] ROOT`)
	os.Exit(2)
}

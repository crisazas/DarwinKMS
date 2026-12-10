// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
)

// macOS ARM64 dyld_shared_cache_arm64e preparation for ikernel:
//   - Applies slide info v5 at slide 0 (raw pointers, no PAC signatures).
//   - Rewrites `mrs xN, tpidrro_el0` -> `mov xN, x18`.
//   - Rewrites PAC instructions to their plain forms (preserving libcorecrypto.dylib
//     for its FIPS self-test), and optionally LDAPR -> LDAR.
//   - Intentionally applies ZERO iOS-specific QuartzCore code patches.

const (
	pageAttrNoRebase = 0xFFFF
	mrsTpidrroMask   = 0xFFFFFFE0
	mrsTpidrro       = 0xD53BD060
	movFromX18       = 0xAA1203E0

	machMagic64    = 0xFEEDFACF
	cpuTypeArm64   = 0x0100000C
	lcSegment64    = 0x19
	lcIDDylib      = 0xD
	sectInstrPure  = 0x80000000
	sectInstrSome  = 0x00000400
	insnNop        = 0xD503201F
	insnRet        = 0xD65F03C0
	insnRetaa      = 0xD65F0BFF
	insnRetab      = 0xD65F0FFF
	insnBr         = 0xD61F0000
	authBranchMask = 0xFFDFF800
	authBranchReg  = 0xD71F0800
	authBranchZero = 0xD61F0800
	pacAutMask     = 0xFFFFE000
	pacAut         = 0xDAC10000
	pacAutZero     = 0xDAC12000
	xpacdMask      = 0xFFFFFFE0
	xpacd          = 0xDAC147E0
	ldraaMask      = 0xFF200400
	ldraa          = 0xF8200400
	ldrUnsignedOff = 0xF9400000
	ldurUnscaled   = 0xF8400000
	ldrPreIndex    = 0xF8400C00
	ldaprMask      = 0x3FFFFC00
	ldapr          = 0x38BFC000
	ldar           = 0x08DFFC00
)

var le = binary.LittleEndian

var codeKeep = map[string]bool{
	"/usr/lib/system/libcorecrypto.dylib": true,
}

type macCodePatch struct {
	name   string
	addr   uint64
	expect []uint32
	words  []uint32
}

// Verified macOS 27.2.1 (26B131) shared cache patches (each checked against expect):
// - libsystem_malloc xzone pointer-range reservation (0x7180000000 + 24 GiB):
//   on 39-bit Android hosts, Bionic Scudo occupies 0x70..0x7f so fixed mach_vm_map
//   returns KERN_NO_SPACE (3). Clearing the strict-abort flag lets libmalloc take
//   its built-in graceful fallback path cleanly.
var macCodePatches = []macCodePatch{
	{
		name:   "libsystem_malloc xzone KERN_NO_SPACE fallback (26B131)",
		addr:   0x181E8C00C,
		expect: []uint32{0x39556108}, // ldrb w8, [x8, #0x558]
		words:  []uint32{0x52800008}, // mov w8, #0
	},
}

func applyMacCodePatches(b []byte) int {
	done := 0
	for _, p := range macCodePatches {
		for _, m := range plainMappings(b) {
			if p.addr < m.addr || p.addr+uint64(len(p.words)*4) > m.addr+m.size {
				continue
			}
			off := m.foff + p.addr - m.addr
			same := true
			for i, w := range p.words {
				same = same && le.Uint32(b[off+uint64(i)*4:]) == w
			}
			if same {
				done++
				break
			}
			match := true
			for i, w := range p.expect {
				if le.Uint32(b[off+uint64(i)*4:]) != w {
					match = false
					break
				}
			}
			if match {
				for i, w := range p.words {
					le.PutUint32(b[off+uint64(i)*4:], w)
				}
				fmt.Printf("  [patch] %s @ %#x\n", p.name, p.addr)
				done++
			}
			break
		}
	}
	return done
}

type cacheMapping struct {
	addr, size, foff, sfoff, sfsize uint64
	maxp, initp                     uint32
}

func slideMappings(b []byte) []cacheMapping {
	off, count := le.Uint32(b[0x138:]), le.Uint32(b[0x13c:])
	if off == 0 {
		return nil
	}
	var out []cacheMapping
	for i := uint32(0); i < count; i++ {
		p := b[off+i*56:]
		out = append(out, cacheMapping{
			addr:   le.Uint64(p),
			size:   le.Uint64(p[8:]),
			foff:   le.Uint64(p[16:]),
			sfoff:  le.Uint64(p[24:]),
			sfsize: le.Uint64(p[32:]),
			maxp:   le.Uint32(p[48:]),
			initp:  le.Uint32(p[52:]),
		})
	}
	return out
}

func plainMappings(b []byte) []cacheMapping {
	off, count := le.Uint32(b[0x10:]), le.Uint32(b[0x14:])
	var out []cacheMapping
	for i := uint32(0); i < count; i++ {
		p := b[off+i*32:]
		out = append(out, cacheMapping{
			addr:  le.Uint64(p),
			size:  le.Uint64(p[8:]),
			foff:  le.Uint64(p[16:]),
			maxp:  le.Uint32(p[24:]),
			initp: le.Uint32(p[28:]),
		})
	}
	return out
}

func applySlideV5(b []byte, m cacheMapping) (int, error) {
	s := b[m.sfoff:]
	version, pageSize, count := le.Uint32(s), le.Uint32(s[4:]), le.Uint32(s[8:])
	if version != 5 {
		return 0, fmt.Errorf("slide info v%d not handled (mapping at %#x)", version, m.addr)
	}
	valueAdd := le.Uint64(s[16:])
	fixed := 0
	for page := uint32(0); page < count; page++ {
		start := le.Uint16(s[24+page*2:])
		if start == pageAttrNoRebase {
			continue
		}
		loc := m.foff + uint64(page)*uint64(pageSize) + uint64(start)
		for {
			raw := le.Uint64(b[loc:])
			offset := raw & (1<<34 - 1)
			next := (raw >> 52) & 0x7FF
			var value uint64
			if raw>>63 != 0 {
				value = valueAdd + offset
			} else {
				value = (valueAdd + offset) | ((raw>>34)&0xFF)<<56
			}
			le.PutUint64(b[loc:], value)
			fixed++
			if next == 0 {
				break
			}
			loc += next * 8
		}
	}
	return fixed, nil
}

func rewriteTpidrro(b []byte, m cacheMapping) int {
	n := 0
	for off := m.foff; off+4 <= m.foff+m.size; off += 4 {
		if w := le.Uint32(b[off:]); w&mrsTpidrroMask == mrsTpidrro {
			le.PutUint32(b[off:], movFromX18|(w&0x1F))
			n++
		}
	}
	return n
}

func plainLdapr(w uint32) uint32 {
	if w&ldaprMask != ldapr {
		return 0
	}
	return ldar | w&0xC00003FF
}

func plainPauth(w uint32) uint32 {
	switch {
	case w == insnRetaa || w == insnRetab:
		return insnRet
	case w&authBranchMask == authBranchReg,
		w&authBranchMask == authBranchZero && w&0x1F == 0x1F:
		return insnBr | w&(1<<21) | w&(0x1F<<5)
	case w&pacAutMask == pacAut,
		w&pacAutMask == pacAutZero && (w>>5)&0x1F == 0x1F,
		w&xpacdMask == xpacd:
		return insnNop
	case w&ldraaMask == ldraa:
		rn, rt := (w>>5)&0x1F, w&0x1F
		off := (int32((w>>12)&0x1FF) - int32((w>>13)&0x200)) * 8
		switch {
		case w&(1<<11) != 0:
			if rn == rt || off < -256 || off > 255 {
				return 0
			}
			return ldrPreIndex | uint32(off)&0x1FF<<12 | rn<<5 | rt
		case off >= 0:
			return ldrUnsignedOff | uint32(off/8)<<10 | rn<<5 | rt
		case off >= -256:
			return ldurUnscaled | uint32(off)&0x1FF<<12 | rn<<5 | rt
		}
	}
	return 0
}

func installName(b []byte, cmds [][3]uint64) string {
	for _, c := range cmds {
		lc, size := c[0], c[2]
		if c[1] != lcIDDylib || size < 24 {
			continue
		}
		at := uint64(le.Uint32(b[lc+8:]))
		if at >= size {
			return ""
		}
		name := b[lc+at : lc+size]
		if i := bytes.IndexByte(name, 0); i >= 0 {
			name = name[:i]
		}
		return string(name)
	}
	return ""
}

func rewriteCode(b []byte, m cacheMapping, ldarMode bool) int {
	n := 0
	end := m.foff + m.size
	for h := m.foff; h+32 <= end; h += 0x1000 {
		if le.Uint32(b[h:]) != machMagic64 || le.Uint32(b[h+4:]) != cpuTypeArm64 {
			continue
		}
		ncmds, cmdsEnd := le.Uint32(b[h+16:]), h+32+uint64(le.Uint32(b[h+20:]))
		if cmdsEnd > end {
			continue
		}
		var cmds [][3]uint64
		for i, lc := uint32(0), h+32; i < ncmds && lc+8 <= cmdsEnd; i++ {
			cmd, size := le.Uint32(b[lc:]), uint64(le.Uint32(b[lc+4:]))
			if size < 8 || lc+size > cmdsEnd {
				break
			}
			cmds = append(cmds, [3]uint64{lc, uint64(cmd), size})
			lc += size
		}
		if codeKeep[installName(b, cmds)] {
			continue
		}
		for _, c := range cmds {
			lc, size := c[0], c[2]
			if c[1] != lcSegment64 || size < 72 {
				continue
			}
			nsects := uint64(le.Uint32(b[lc+64:]))
			for s := lc + 72; s+80 <= lc+size && nsects > 0; s, nsects = s+80, nsects-1 {
				addr, ssize, flags := le.Uint64(b[s+32:]), le.Uint64(b[s+40:]), le.Uint32(b[s+64:])
				if flags&(sectInstrPure|sectInstrSome) == 0 || addr < m.addr || addr+ssize > m.addr+m.size {
					continue
				}
				from := m.foff + addr - m.addr
				for off := from; off+4 <= from+ssize; off += 4 {
					w := le.Uint32(b[off:])
					p := plainPauth(w)
					if p == 0 && ldarMode {
						p = plainLdapr(w)
					}
					if p != 0 {
						le.PutUint32(b[off:], p)
						n++
					}
				}
			}
		}
	}
	return n
}

func mapFile(path string, writable bool, fn func(b []byte) error) error {
	mode := os.O_RDONLY
	prot := syscall.PROT_READ
	if writable {
		mode = os.O_RDWR
		prot |= syscall.PROT_WRITE
	}
	f, err := os.OpenFile(path, mode, 0)
	if err != nil {
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil || info.Size() < 0x200 {
		return err
	}
	b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), prot, syscall.MAP_SHARED)
	if err != nil {
		return err
	}
	defer syscall.Munmap(b)
	return fn(b)
}

func isIgnoredCacheExt(ext string) bool {
	return ext == ".atlas" || ext == ".symbols" || ext == ".map" || ext == ".json"
}

func inspectCacheCmd(args []string) error {
	if len(args) != 1 {
		usage()
	}
	dir := args[0]
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	sort.Strings(all)
	if len(all) == 0 {
		return fmt.Errorf("no dyld_shared_cache_arm64e* in %s", dir)
	}
	var totalBytes int64
	var minAddr uint64 = ^uint64(0)
	var maxAddr uint64
	roCount, wrCount, wrFiles := 0, 0, 0
	slideVersions := map[uint32]int{}

	for _, p := range all {
		ext := filepath.Ext(p)
		if isIgnoredCacheExt(ext) {
			info, _ := os.Stat(p)
			if info != nil {
				fmt.Printf("  [aux ] %-40s %7.1f MiB\n", filepath.Base(p), float64(info.Size())/(1<<20))
			}
			continue
		}
		info, _ := os.Stat(p)
		if info != nil {
			totalBytes += info.Size()
		}
		isMain := filepath.Base(p) == "dyld_shared_cache_arm64e"
		err := mapFile(p, false, func(b []byte) error {
			if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
				return nil
			}
			if isMain {
				magic := strings.TrimRight(string(b[:16]), "\x00 ")
				dyldMH := le.Uint64(b[0x78:])
				dyldEntry := le.Uint64(b[0x80:])
				regionSize := le.Uint64(b[0xE8:])
				imagesOff := le.Uint32(b[0x1C0:])
				imagesCount := le.Uint32(b[0x1C4:])
				dynOff := le.Uint64(b[0x1F0:])
				dynSize := le.Uint64(b[0x1F8:])
				fmt.Printf("Main header: magic=%q dyldMH=%#x dyldEntry=%#x sharedRegionSize=%#x (%.2f GiB)\n",
					magic, dyldMH, dyldEntry, regionSize, float64(regionSize)/(1<<30))
				fmt.Printf("  images=%d (off=%#x) dynamicDataOffset=%#x dynamicDataSize=%#x\n",
					imagesCount, imagesOff, dynOff, dynSize)
			}
			hasWr := false
			for _, m := range plainMappings(b) {
				if m.addr < minAddr {
					minAddr = m.addr
				}
				if m.addr+m.size > maxAddr {
					maxAddr = m.addr + m.size
				}
				if (m.maxp&2) != 0 || (m.initp&2) != 0 {
					wrCount++
					hasWr = true
				} else {
					roCount++
				}
			}
			if hasWr {
				wrFiles++
			}
			for _, m := range slideMappings(b) {
				if m.sfsize == 0 {
					continue
				}
				ver := le.Uint32(b[m.sfoff:])
				slideVersions[ver]++
			}
			return nil
		})
		if err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
	}
	fmt.Printf("\nSummary:\n")
	fmt.Printf("  Cache files (excl. aux): %.2f GiB\n", float64(totalBytes)/(1<<30))
	fmt.Printf("  VA span: %#x .. %#x (%.2f GiB)\n", minAddr, maxAddr, float64(maxAddr-minAddr)/(1<<30))
	fmt.Printf("  Mappings: ro=%d (ikernel kMaxRoRanges=256), wr=%d (kMaxWrMaps=256), wrFiles=%d (kMaxWrFiles=64)\n",
		roCount, wrCount, wrFiles)
	fmt.Printf("  Slide info versions: %v\n", slideVersions)
	return nil
}

func cacheCmd(args []string) error {
	fl := flag.NewFlagSet("cache", flag.ExitOnError)
	ldarMode := fl.Bool("ldar", false, "rewrite LDAPR to LDAR for hosts without RCpc")
	keepAux := fl.Bool("keep-aux", false, "keep .atlas/.symbols/.map files")
	patchOnly := fl.Bool("patch-only", false, "apply verified macOS code patches only")
	_ = fl.Parse(args)
	if fl.NArg() != 1 {
		usage()
	}
	dir := fl.Arg(0)
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	sort.Strings(all)
	var files []string
	for _, p := range all {
		ext := filepath.Ext(p)
		if isIgnoredCacheExt(ext) {
			if !*keepAux && !*patchOnly {
				_ = os.Remove(p)
			}
			continue
		}
		files = append(files, p)
	}
	if len(files) == 0 {
		return fmt.Errorf("no dyld_shared_cache_arm64e* in %s", dir)
	}
	if *patchOnly {
		total := 0
		for _, p := range files {
			if err := mapFile(p, true, func(b []byte) error {
				if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
					return nil
				}
				total += applyMacCodePatches(b)
				return nil
			}); err != nil {
				return fmt.Errorf("%s: %w", filepath.Base(p), err)
			}
		}
		fmt.Printf("patch-only complete: %d patch(es) active\n", total)
		return nil
	}

	var done, totalSlide, totalTpidr, totalPauth atomic.Int64
	var failure error
	var mu sync.Mutex
	next := make(chan string)
	var wg sync.WaitGroup
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for p := range next {
				var sl, tp, pa int
				err := mapFile(p, true, func(b []byte) error {
					if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
						return nil
					}
					for _, m := range slideMappings(b) {
						if m.sfsize == 0 {
							continue
						}
						n, err := applySlideV5(b, m)
						if err != nil {
							return err
						}
						sl += n
					}
					for _, m := range plainMappings(b) {
						if m.initp&4 != 0 {
							tp += rewriteTpidrro(b, m)
							pa += rewriteCode(b, m, *ldarMode)
						}
					}
					applyMacCodePatches(b)
					return nil
				})
				totalSlide.Add(int64(sl))
				totalTpidr.Add(int64(tp))
				totalPauth.Add(int64(pa))
				mu.Lock()
				if err != nil && failure == nil {
					failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
				}
				n := done.Add(1)
				fmt.Printf("  [%d/%d] %s (rebases=%d tpidrro=%d pauth=%d)\n",
					n, len(files), filepath.Base(p), sl, tp, pa)
				mu.Unlock()
			}
		}()
	}
	for _, p := range files {
		next <- p
	}
	close(next)
	wg.Wait()
	if failure != nil {
		return failure
	}
	fmt.Printf("cache prepared: %d files, rebases=%d, tpidrro=%d, pauth=%d (no iOS codePatches)\n",
		len(files), totalSlide.Load(), totalTpidr.Load(), totalPauth.Load())
	return nil
}

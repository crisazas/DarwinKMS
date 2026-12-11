// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"hash/fnv"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/blacktop/lzfse-cgo"
)

type kv struct {
	k string
	v value
}

type value interface{}

type (
	vStr   string
	vData  []byte
	vNum   uint64
	vU32   uint64
	vBool  bool
	vArray []value
	vDict  []kv
)

func (d vDict) get(k string) (value, int) {
	for i, e := range d {
		if e.k == k {
			return e.v, i
		}
	}
	return nil, -1
}

func (d *vDict) set(k string, v value) {
	if _, i := d.get(k); i >= 0 {
		(*d)[i].v = v
		return
	}
	*d = append(*d, kv{k, v})
}

func (d *vDict) del(k string) {
	if _, i := d.get(k); i >= 0 {
		*d = append((*d)[:i], (*d)[i+1:]...)
	}
}

type dtProp struct {
	name        string
	value       []byte
	placeholder bool
}

type dtNode struct {
	props    []dtProp
	children []*dtNode
}

func (n *dtNode) prop(name string) ([]byte, bool) {
	for _, p := range n.props {
		if p.name == name {
			return p.value, true
		}
	}
	return nil, false
}

func parseDT(b []byte) (*dtNode, error) {
	var node func(off int) (*dtNode, int, error)
	node = func(off int) (*dtNode, int, error) {
		if off+8 > len(b) {
			return nil, 0, fmt.Errorf("short device tree")
		}
		nprops, nchildren := int(le.Uint32(b[off:])), int(le.Uint32(b[off+4:]))
		off += 8
		n := &dtNode{}
		for i := 0; i < nprops; i++ {
			if off+36 > len(b) {
				return nil, 0, fmt.Errorf("short device tree")
			}
			name := string(bytes.SplitN(b[off:off+32], []byte{0}, 2)[0])
			length := le.Uint32(b[off+32:])
			placeholder := length&0x80000000 != 0
			length &= 0x7FFFFFFF
			if off+36+int(length) > len(b) {
				return nil, 0, fmt.Errorf("short device tree")
			}
			n.props = append(n.props, dtProp{name, b[off+36 : off+36+int(length)], placeholder})
			off += 36 + int((length+3)&^3)
		}
		for i := 0; i < nchildren; i++ {
			c, next, err := node(off)
			if err != nil {
				return nil, 0, err
			}
			n.children = append(n.children, c)
			off = next
		}
		return n, off, nil
	}
	n, _, err := node(0)
	return n, err
}

func im4pPayload(b []byte) ([]byte, error) {
	header := func(p int) (tag byte, start, end int, err error) {
		if p+2 > len(b) {
			return 0, 0, 0, fmt.Errorf("short IM4P")
		}
		tag = b[p]
		l := int(b[p+1])
		start = p + 2
		if l&0x80 != 0 {
			n := l & 0x7F
			if n > 4 || start+n > len(b) {
				return 0, 0, 0, fmt.Errorf("bad IM4P length")
			}
			l = 0
			for i := 0; i < n; i++ {
				l = l<<8 | int(b[start+i])
			}
			start += n
		}
		if start+l > len(b) {
			return 0, 0, 0, fmt.Errorf("short IM4P")
		}
		return tag, start, start + l, nil
	}
	tag, p, end, err := header(0)
	if err != nil || tag != 0x30 {
		return nil, fmt.Errorf("not an IM4P")
	}
	var fields [][]byte
	var tags []byte
	for p < end {
		t, s, e, err := header(p)
		if err != nil {
			return nil, err
		}
		fields, tags = append(fields, b[s:e]), append(tags, t)
		p = e
	}
	if len(fields) < 4 || string(fields[0]) != "IM4P" || tags[3] != 0x04 {
		return nil, fmt.Errorf("not an IM4P")
	}
	payload := fields[3]
	if bytes.HasPrefix(payload, []byte("bvx")) {
		out := lzfse.DecodeBuffer(payload)
		if len(out) == 0 {
			return nil, fmt.Errorf("cannot decompress IM4P payload")
		}
		return out, nil
	}
	return payload, nil
}

func loadDT(path string) (*dtNode, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if len(b) > 0 && b[0] == 0x30 {
		if b, err = im4pPayload(b); err != nil {
			return nil, err
		}
	}
	return parseDT(b)
}

func u32(v uint32) []byte { return binary.LittleEndian.AppendUint32(nil, v) }
func u64(v uint64) []byte { return binary.LittleEndian.AppendUint64(nil, v) }
func cstr(b []byte) string { return string(bytes.SplitN(b, []byte{0}, 2)[0]) }

func inspectDTCmd(args []string) error {
	if len(args) != 1 {
		usage()
	}
	dt, err := loadDT(args[0])
	if err != nil {
		return err
	}
	var walk func(n *dtNode, depth int)
	walk = func(n *dtNode, depth int) {
		name := "device-tree"
		if v, ok := n.prop("name"); ok && cstr(v) != "" {
			name = cstr(v)
		}
		indent := strings.Repeat("  ", depth)
		extra := ""
		if v, ok := n.prop("model"); ok {
			extra += fmt.Sprintf(" model=%q", cstr(v))
		}
		if v, ok := n.prop("compatible"); ok {
			parts := strings.Split(strings.TrimRight(string(v), "\x00"), "\x00")
			extra += fmt.Sprintf(" compat=%q", strings.Join(parts, ","))
		}
		if v, ok := n.prop("device_type"); ok {
			extra += fmt.Sprintf(" type=%q", cstr(v))
		}
		if depth <= 2 || strings.Contains(name, "disp") || strings.Contains(name, "dcp") ||
			strings.Contains(name, "chosen") || strings.Contains(name, "product") ||
			strings.Contains(name, "hid") || strings.Contains(name, "sgx") ||
			strings.Contains(name, "gpu") || strings.Contains(name, "pmgr") {
			fmt.Printf("%s%s%s (props=%d children=%d)\n", indent, name, extra, len(n.props), len(n.children))
		}
		for _, c := range n.children {
			walk(c, depth+1)
		}
	}
	walk(dt, 0)
	return nil
}

type regNode struct {
	name, class string
	chain       []string
	planes      uint64
	props       vDict
	id          uint64
	children    []*regNode
}

var baseChain = []string{"IOService", "IORegistryEntry", "OSObject"}

func cat(a []string, b ...string) []string { return append(append([]string{}, b...), a...) }

type ids struct{ next uint64 }

func (i *ids) take() uint64 { i.next++; return i.next - 1 }

func strs(s ...string) vArray {
	var a vArray
	for _, x := range s {
		a = append(a, vStr(x))
	}
	return a
}

func volumeUUID(bsd string) string {
	h := fnv.New32a()
	_, _ = h.Write([]byte("macos-" + bsd))
	return fmt.Sprintf("DAC0%08X-0000-4000-8000-000000000001", h.Sum32()%0xFFFFFFFF)
}

func service(name, cls string, chain []string, props vDict, id *ids) *regNode {
	p := vDict{
		{"IOClass", vStr(cls)},
		{"IOProviderClass", vStr("IOResources")},
		{"IOMatchCategory", vStr(cls)},
		{"IOUserClientClass", vStr(cls + "UserClient")},
	}
	for _, e := range props {
		p.set(e.k, e.v)
	}
	return &regNode{name: name, class: cls, chain: cat(chain, cls), planes: 1, props: p, id: id.take()}
}

func buildMacRegistry(dt *dtNode) *regNode {
	id := &ids{0x100000100}

	modelStr := "MacBookAir10,1"
	if v, ok := dt.prop("model"); ok && cstr(v) != "" {
		modelStr = cstr(v)
	}
	compatBytes := []byte("J313AP\x00MacBookAir10,1\x00AppleARM\x00")
	if v, ok := dt.prop("compatible"); ok && len(v) > 0 {
		compatBytes = v
	}
	platName := cstr(compatBytes)
	if platName == "" {
		platName = "J313AP"
	}

	fills := map[string][]byte{
		"serial-number":           []byte("C02MAC00DKMS\x00"),
		"mlb-serial-number":       []byte("C02MAC000000000AB\x00"),
		"region-info":             []byte("LL/A\x00"),
		"model-number":            []byte("MGN63\x00"),
		"regulatory-model-number": []byte("A2337\x00"),
		"config-number":           make([]byte, 16),
		"unique-chip-id":          u64(0x001A2B3C4D5E7001),
		"chip-id":                 u32(0x8103),
		"board-id":                u32(0x22),
		"mac-address-wifi0":       {0x02, 0xda, 0x7c, 0x00, 0x00, 0x01},
		"mac-address-bluetooth0":  {0x02, 0xda, 0x7c, 0x00, 0x00, 0x02},
		"mac-address-ethernet0":   {0x02, 0xda, 0x7c, 0x00, 0x00, 0x03},
		"local-mac-address":       {0x02, 0xda, 0x7c, 0x00, 0x00, 0x01},
	}

	added := map[string][]kv{
		"sep": {{"sepfw-loaded", vData(u32(1))}},
		// Report an H10 SoC generation in IODeviceTree:/arm-io so MobileGestalt marks
		// universal-buffer-compression / buffer-compression unsupported and QuartzCore
		// composites into an 8-bit BGRA framebuffer instead of 2-plane 10-bit 'b3a8'.
		"arm-io": {{"soc-generation", vData("H10\x00")}},
		"chosen": {
			{"display-scale", vData(u32(2))},
			{"certificate-production-status", vData(u32(1))},
			{"certificate-security-mode", vData(u32(1))},
			{"effective-production-status-ap", vData(u32(0))},
			{"effective-production-status-sep", vData(u32(1))},
			{"effective-security-mode-ap", vData(u32(1))},
			{"effective-security-mode-sep", vData(u32(1))},
		},
	}

	removed := map[string]bool{"xART": true}

	var dtToNodes func(n *dtNode) *regNode
	dtToNodes = func(n *dtNode) *regNode {
		var props vDict
		for _, p := range n.props {
			if p.placeholder {
				if f, ok := fills[p.name]; ok {
					props.set(p.name, vData(f))
				}
				continue
			}
			props.set(p.name, vData(p.value))
		}
		name := "device-tree"
		if v, ok := n.prop("name"); ok && cstr(v) != "" {
			name = cstr(v)
		}
		for _, e := range added[name] {
			props.set(e.k, e.v)
		}
		r := &regNode{
			name:   name,
			class:  "IOService",
			chain:  []string{"IOService", "IORegistryEntry", "OSObject"},
			planes: 2,
			props:  props,
			id:     id.take(),
		}
		for _, c := range n.children {
			v, _ := c.prop("name")
			if removed[cstr(v)] {
				continue
			}
			r.children = append(r.children, dtToNodes(c))
		}
		return r
	}

	tree := dtToNodes(dt)

	ioResources := service("IOResources", "IOResources", baseChain, vDict{
		{"IOKit", vBool(true)},
		{"IOBSD", vBool(true)},
		{"IOConsoleUsers", vBool(true)},
	}, id)
	ioResources.children = []*regNode{
		service("AppleKeyStore", "AppleKeyStore", baseChain, nil, id),
		{
			name:   "IOHIDSystem",
			class:  "IOHIDSystem",
			chain:  append([]string{"IOHIDSystem"}, baseChain...),
			planes: 1,
			id:     id.take(),
			props: vDict{
				{"IOClass", vStr("IOHIDSystem")},
				{"IOProviderClass", vStr("IOResources")},
				{"IOUserClientClass", vStr("IOHIDParamUserClient")},
				{"HIDIdleTime", vNum(0)},
				{"HIDClickTime", vNum(500000000)},
				{"HIDKeyRepeat", vNum(83333333)},
				{"HIDInitialKeyRepeat", vNum(500000000)},
				{"HIDClickSpace", vData(append(u32(5), u32(5)...))},
				{"HIDParameters", vDict{
					{"HIDClickTime", vNum(500000000)},
					{"HIDKeyRepeat", vNum(83333333)},
					{"HIDInitialKeyRepeat", vNum(500000000)},
					{"HIDPointerAcceleration", vNum(0x10000)},
					{"HIDScrollAcceleration", vNum(0x10000)},
					{"HIDTrackpadAcceleration", vNum(0x10000)},
					{"HIDClickSpace", vData(append(u32(5), u32(5)...))},
				}},
			},
		},
	}

	services := []*regNode{
		service("AppleMobileFileIntegrity", "AppleMobileFileIntegrity", baseChain, nil, id),
		service("IOPMrootDomain", "IOPMrootDomain", baseChain, vDict{
			{"SleepSupported", vBool(false)},
			{"System Capabilities", vNum(0x1f)},
		}, id),
		service("IOSurfaceRoot", "IOSurfaceRoot", baseChain, nil, id),
		service("AppleSEPManager", "AppleSEPManager", baseChain, nil, id),
		service("IOKitDiagnostics", "IOKitDiagnostics", baseChain, nil, id),
		service("IOUserServer", "IOUserServer", baseChain, nil, id),
	}

	// APFS storage hierarchy for macOS (System sealed + Data RW + Preboot + VM).
	media := []string{"IOMedia", "IOStorage", "IOService", "IORegistryEntry", "OSObject"}
	const apfsContent = "41504653-0000-11AA-AA11-00306543ECAC"
	roleValues := map[string]uint64{
		"System": 0x1, "User": 0x2, "Recovery": 0x4, "VM": 0x8, "Preboot": 0x10,
		"Installer": 0x20, "Data": 0x40, "Update": 0xC0, "xART": 0x100, "Hardware": 0x140,
	}
	volume := func(bsd, role, name string, writable, sealed bool, snapshot string) *regNode {
		parts := strings.Split(bsd, "s")
		minor, _ := strconv.Atoi(parts[len(parts)-1])
		sealedStr := "No"
		if sealed {
			sealedStr = "Yes"
		}
		props := vDict{
			{"BSD Name", vStr(bsd)}, {"RoleValue", vNum(roleValues[role])},
			{"BSD Major", vNum(1)}, {"BSD Minor", vNum(uint64(minor + 3))},
			{"Role", strs(role)}, {"FullName", vStr(name)}, {"UUID", vStr(volumeUUID(bsd))},
			{"Content", vStr(apfsContent)}, {"Writable", vBool(writable)}, {"Sealed", vStr(sealedStr)},
			{"Whole", vBool(false)}, {"Leaf", vBool(true)}, {"Removable", vBool(false)},
			{"Ejectable", vBool(false)}, {"Encrypted", vBool(false)}, {"Size", vNum(64 << 30)},
			{"Preferred Block Size", vNum(4096)}, {"Open", vBool(true)}, {"Status", vStr("Online")},
		}
		var kids []*regNode
		if snapshot != "" {
			kids = append(kids, &regNode{
				name: snapshot, class: "AppleAPFSSnapshot",
				chain: cat(media, "AppleAPFSSnapshot"), planes: 1, id: id.take(),
				props: vDict{
					{"BSD Name", vStr(bsd + "s1")}, {"Role", strs(role)},
					{"Content", vStr(apfsContent)}, {"Writable", vBool(false)},
				},
			})
		}
		return &regNode{
			name: name, class: "AppleAPFSVolume", chain: cat(media, "AppleAPFSVolume"),
			planes: 1, id: id.take(), props: props, children: kids,
		}
	}
	container := &regNode{
		name: "AppleAPFSContainer", class: "AppleAPFSContainer",
		chain:  []string{"AppleAPFSContainer", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: id.take(),
		props: vDict{
			{"BSD Name", vStr("disk0s1")},
			{"Content", vStr("EF57347C-0000-11AA-AA11-00306543ECAC")},
			{"UUID", vStr("DAC00000-0000-4000-8000-0000000000C0")},
		},
		children: []*regNode{
			volume("disk0s1s1", "System", "Macintosh HD", false, true, "com.apple.os.update-0000000000000000"),
			volume("disk0s1s2", "Data", "Data", true, false, ""),
			volume("disk0s1s3", "Preboot", "Preboot", true, false, ""),
			volume("disk0s1s4", "VM", "VM", true, false, ""),
			volume("disk0s1s5", "Recovery", "Recovery", true, false, ""),
			volume("disk0s1s6", "Update", "Update", true, false, ""),
		},
	}
	// Apple Silicon Macs also have the Internal System Container (iSC, GPT GUID 69646961-6700-11AA-AA11-00306543ECAC)
	// holding iSCPreboot (Preboot), xART, and Hardware; apfs_boot_util waits for it via IOServiceFirstMatch.
	const iscGUID = "69646961-6700-11AA-AA11-00306543ECAC"
	iscContainer := &regNode{
		name: "AppleAPFSContainer", class: "AppleAPFSContainer",
		chain:  []string{"AppleAPFSContainer", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: id.take(),
		props: vDict{
			{"BSD Name", vStr("disk0s2")},
			{"Content", vStr("EF57347C-0000-11AA-AA11-00306543ECAC")},
			{"UUID", vStr("DAC00000-0000-4000-8000-0000000000C1")},
		},
		children: []*regNode{
			volume("disk0s2s1", "Preboot", "iSCPreboot", true, false, ""),
			volume("disk0s2s2", "xART", "xART", true, false, ""),
			volume("disk0s2s3", "Hardware", "Hardware", true, false, ""),
		},
	}
	physical := &regNode{
		name: "APPLE SSD", class: "IOMedia", chain: media, planes: 1, id: id.take(),
		props: vDict{
			{"BSD Name", vStr("disk0")}, {"Whole", vBool(true)}, {"Size", vNum(128 << 30)},
			{"BSD Major", vNum(1)}, {"BSD Minor", vNum(0)}, {"Preferred Block Size", vNum(4096)},
			{"Content", vStr("GUID_partition_scheme")},
		},
		children: []*regNode{
			{
				name: "Container", class: "IOMedia", chain: media, planes: 1, id: id.take(),
				props: vDict{
					{"BSD Name", vStr("disk0s1")},
					{"Content", vStr(strings.Replace(apfsContent, "41504653", "7C3457EF", 1))},
					{"Content Hint", vStr(strings.Replace(apfsContent, "41504653", "7C3457EF", 1))},
					{"BSD Major", vNum(1)}, {"BSD Minor", vNum(1)}, {"Preferred Block Size", vNum(4096)},
					{"Whole", vBool(false)}, {"Size", vNum(128 << 30)},
				},
				children: []*regNode{container},
			},
			{
				name: "iSCContainer", class: "IOMedia", chain: media, planes: 1, id: id.take(),
				props: vDict{
					{"BSD Name", vStr("disk0s2")},
					{"Content", vStr(iscGUID)},
					{"Content Hint", vStr(iscGUID)},
					{"BSD Major", vNum(1)}, {"BSD Minor", vNum(2)}, {"Preferred Block Size", vNum(4096)},
					{"Whole", vBool(false)}, {"Size", vNum(512 << 20)},
				},
				children: []*regNode{iscContainer},
			},
		},
	}
	services = append(services, physical)

	// HID services: desktop keyboard (0x01/0x06), pointer (0x01/0x02), and consumer buttons (0x0C/0x01).
	hidChain := append([]string{"IOHIDEventDriver", "IOHIDEventService"}, baseChain...)
	hid := func(name, product string, page, usage uint64, extra vDict) *regNode {
		props := vDict{
			{"IOClass", vStr("IOHIDEventDriver")},
			{"IOProviderClass", vStr("IOHIDInterface")},
			{"IOUserClientClass", vStr("IOHIDEventServiceUserClient")},
			{"HIDServiceSupport", vBool(true)},
			{"Built-In", vBool(true)},
			{"Transport", vStr("SPI")},
			{"Product", vStr(product)},
			{"Manufacturer", vStr("Apple Inc.")},
			{"VendorID", vNum(0x05AC)},
			{"ProductID", vNum(0)},
			{"LocationID", vNum(0)},
			{"PrimaryUsagePage", vNum(page)},
			{"PrimaryUsage", vNum(usage)},
			{"DeviceUsagePairs", vArray{vDict{{"DeviceUsagePage", vNum(page)}, {"DeviceUsage", vNum(usage)}}}},
			{"ReportInterval", vNum(8333)},
		}
		for _, e := range extra {
			props.set(e.k, e.v)
		}
		return &regNode{name: name, class: "IOHIDEventDriver", chain: hidChain, planes: 1, id: id.take(), props: props}
	}
	services = append(services, hid("keyboard", "Apple Internal Keyboard", 0x01, 0x06, nil))
	services = append(services, hid("pointer", "Apple Internal Trackpad", 0x01, 0x02, nil))
	services = append(services, hid("buttons", "Buttons", 0x0C, 0x01, nil))

	var find func(n *regNode, name string) *regNode
	find = func(n *regNode, name string) *regNode {
		if n.name == name {
			return n
		}
		for _, c := range n.children {
			if r := find(c, name); r != nil {
				return r
			}
		}
		return nil
	}
	var drop func(n *regNode, name string)
	drop = func(n *regNode, name string) {
		kept := n.children[:0]
		for _, c := range n.children {
			if c.name != name {
				kept = append(kept, c)
			}
		}
		n.children = kept
		for _, c := range n.children {
			drop(c, name)
		}
	}
	drop(tree, "wlan")
	drop(tree, "baseband")
	drop(tree, "dispext0")
	drop(tree, "dart-dispext0")

	dispNode := find(tree, "disp0")
	if dispNode != nil {
		dispNode.children = append(dispNode.children, &regNode{
			name:   "disp0",
			class:  "IOMobileFramebufferShim",
			chain:  append([]string{"IOMobileFramebufferShim", "AppleCLCD2", "AppleCLCD", "IOMobileFramebufferAP", "IOMobileFramebuffer"}, baseChain...),
			planes: 1,
			id:     id.take(),
			props: vDict{
				{"IOClass", vStr("IOMobileFramebufferShim")},
				{"IOProviderClass", vStr("AppleARMIODevice")},
				{"IOUserClientClass", vStr("IOMobileFramebufferUserClient")},
				{"IOMFBDisplayExternal", vBool(false)},
				{"IOMFBSupportsRotation", vBool(true)},
				{"IOMFBNumLayers", vDict{
					{"MaxNumLayers", vU32(1)},
					{"FullFrameRequired", vBool(true)},
				}},
				{"IOFBTransform", vU32(3)},
				{"IOMFBUUID", vStr("00000000-0000-0000-0000-000000000001")},
				{"DisplayContainerID", vStr("00000000-0000-0000-0000-000000000001")},
				{"IOMFBDisplayRefresh", vU32(60)},
				{"Transport", vDict{
					{"Downstream", vStr("DisplayPort")},
					{"Upstream", vStr("DisplayPort")},
				}},
				{"DisplayAttributes", vDict{
					{"ProductAttributes", vDict{
						{"ManufacturerID", vStr("APP")},
						{"LegacyManufacturerID", vU32(0x0610)},
						{"ProductID", vU32(0xA050)},
						{"ProductName", vStr("Color LCD")},
						{"SerialNumber", vU32(0)},
						{"YearOfManufacture", vU32(2025)},
						{"WeekOfManufacture", vU32(1)},
						{"MaxHorizontalImageSize", vU32(6)},
						{"MaxVerticalImageSize", vU32(13)},
					}},
					{"DefaultColorSpaceIsSRGB", vBool(true)},
					{"Chromaticity", vDict{
						{"Red", vDict{{"X", vU32(41943)}, {"Y", vU32(21627)}}},
						{"Green", vDict{{"X", vU32(19661)}, {"Y", vU32(39322)}}},
						{"Blue", vDict{{"X", vU32(9830)}, {"Y", vU32(3932)}}},
					}},
					{"DefaultWhitePoint", vDict{{"X", vU32(20493)}, {"Y", vU32(21561)}}},
				}},
				{"ColorElements", vArray{
					vDict{
						{"ID", vU32(1)},
						{"PixelEncoding", vU32(0)},
						{"Depth", vU32(8)},
						{"Colorimetry", vU32(1)},
						{"EOTF", vU32(0)},
						{"DynamicRange", vU32(0)},
						{"Range", vU32(0)},
						{"Score", vU32(1)},
					},
				}},
				{"TimingElements", vArray{
					vDict{
						{"ID", vU32(1)},
						{"IsPreferred", vBool(true)},
						{"IsVirtual", vBool(false)},
						{"Score", vU32(1)},
						{"HorizontalAttributes", vDict{
							{"Active", vU32(1080)},
							{"Total", vU32(1160)},
							{"PreciseSyncRate", vU32(60 << 16)},
							{"SyncRate", vU32(60 << 16)},
						}},
						{"VerticalAttributes", vDict{
							{"Active", vU32(2340)},
							{"Total", vU32(2400)},
							{"PreciseSyncRate", vU32(60 << 16)},
							{"SyncRate", vU32(60 << 16)},
						}},
						{"ColorModes", vArray{vU32(1)}},
					},
				}},
			},
		})
	}

	platform := &regNode{
		name:   platName,
		class:  "AppleARMPE",
		chain:  []string{"AppleARMPE", "IOPlatformExpertDevice", "IOPlatformExpert", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1,
		id:     id.take(),
		props: vDict{
			{"IOPlatformSerialNumber", vStr("C02MAC00DKMS")},
			{"IOPlatformUUID", vStr("6B0E3C9A-DAC0-4F2A-9C11-DAC000000001")},
			{"model", vData(modelStr + "\x00")},
			{"compatible", vData(compatBytes)},
			{"IOPolledInterface", vStr("")},
		},
		children: services,
	}

	return &regNode{
		name:   "Root",
		class:  "IORegistryEntry",
		chain:  []string{"IORegistryEntry", "OSObject"},
		planes: 3,
		id:     0x100000100 - 1,
		props: vDict{
			{"IOKitBuildVersion", vStr("Darwin Kernel Version 27.2.0")},
			{"OSKernelCPUType", vU32(0x0100000C)},
			{"OSKernelCPUSubtype", vU32(2)},
			{"IORegistryPlanes", vDict{
				{"IOService", vStr("IOService")},
				{"IODeviceTree", vStr("IODeviceTree")},
			}},
		},
		children: []*regNode{ioResources, platform, tree},
	}
}

const (
	sDict, sArray, sNumber, sSymbol, sString, sData, sBool = 0x01000000, 0x02000000, 0x04000000, 0x08000000, 0x09000000, 0x0A000000, 0x0B000000
	sEnd                                                   = 0x80000000
)

type ser struct{ out []byte }

func (s *ser) word(w uint32) { s.out = le.AppendUint32(s.out, w) }
func (s *ser) bytes(b []byte) {
	s.out = append(s.out, b...)
	for len(s.out)%4 != 0 {
		s.out = append(s.out, 0)
	}
}

func (s *ser) value(v value, last bool) {
	e := uint32(0)
	if last {
		e = sEnd
	}
	switch x := v.(type) {
	case vStr:
		s.word(sString | e | uint32(len(x)))
		s.bytes([]byte(x))
	case vData:
		s.word(sData | e | uint32(len(x)))
		s.bytes(x)
	case vNum:
		s.word(sNumber | e | 64)
		s.out = le.AppendUint64(s.out, uint64(x))
	case vU32:
		s.word(sNumber | e | 32)
		s.out = le.AppendUint64(s.out, uint64(x))
	case vBool:
		b := uint32(0)
		if x {
			b = 1
		}
		s.word(sBool | e | b)
	case vDict:
		s.word(sDict | e | uint32(len(x)))
		for i, item := range x {
			kb := append([]byte(item.k), 0)
			s.word(sSymbol | uint32(len(kb)))
			s.bytes(kb)
			s.value(item.v, i == len(x)-1)
		}
	case vArray:
		s.word(sArray | e | uint32(len(x)))
		for i, item := range x {
			s.value(item, i == len(x)-1)
		}
	default:
		panic(fmt.Sprintf("registry: unsupported type %T", v))
	}
}

func nodeValue(n *regNode) value {
	var children vArray
	for _, c := range n.children {
		children = append(children, nodeValue(c))
	}
	if children == nil {
		children = vArray{}
	}
	return vDict{
		{"name", vStr(n.name)},
		{"class", vStr(n.class)},
		{"chain", strs(n.chain...)},
		{"id", vNum(n.id)},
		{"planes", vNum(n.planes)},
		{"props", n.props},
		{"children", children},
	}
}

func registryCmd(args []string) error {
	if len(args) != 2 {
		usage()
	}
	dt, err := loadDT(args[0])
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(args[1]), 0o755); err != nil {
		return err
	}
	s := &ser{out: []byte{0xd3, 0, 0, 0}}
	s.value(nodeValue(buildMacRegistry(dt)), true)
	return os.WriteFile(args[1], s.out, 0o644)
}

func copyTreeIfMissing(src, dst string) error {
	return filepath.WalkDir(src, func(p string, d os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(src, p)
		if err != nil {
			return err
		}
		target := filepath.Join(dst, rel)
		info, err := os.Lstat(p)
		if err != nil {
			return err
		}
		if info.Mode()&os.ModeSymlink != 0 {
			if _, err := os.Lstat(target); err == nil {
				return nil
			}
			link, err := os.Readlink(p)
			if err != nil {
				return err
			}
			_ = os.MkdirAll(filepath.Dir(target), 0o755)
			return os.Symlink(link, target)
		}
		if info.IsDir() {
			return os.MkdirAll(target, info.Mode().Perm()|0o700)
		}
		if _, err := os.Lstat(target); err == nil {
			return nil
		}
		if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
			return err
		}
		data, err := os.ReadFile(p)
		if err != nil {
			return err
		}
		return os.WriteFile(target, data, info.Mode().Perm())
	})
}

// layoutCmd prepares macOS rootfs directories and firmlink-equivalent symlinks inside a flat host root.
func layoutCmd(args []string) error {
	if len(args) != 1 {
		usage()
	}
	root := args[0]
	// Seed Data volume template (/private, /Library, /Users) if present in SSV.
	tmpl := filepath.Join(root, "System/Library/Templates/Data")
	for _, sub := range []string{"private", "Library", "Users"} {
		src := filepath.Join(tmpl, sub)
		if info, err := os.Stat(src); err == nil && info.IsDir() {
			if err := copyTreeIfMissing(src, filepath.Join(root, sub)); err != nil {
				return fmt.Errorf("seed template %s: %w", sub, err)
			}
		}
	}
	dirs := []string{
		"System/Volumes/Data",
		"System/Volumes/Preboot/Cryptexes/OS",
		"System/Volumes/VM",
		"System/Library/Caches/idroid",
		"private/var/tmp",
		"private/var/run",
		"private/var/db/timezone",
		"private/var/db/com.apple.xpc.launchd",
		"private/var/log",
		"private/var/folders",
		"private/var/root/Library/Preferences",
		"private/var/root/Library/Caches",
		"Users/mac/Library/Preferences",
		"Users/mac/Library/Caches",
		"Users/Shared",
		"Volumes",
	}
	for _, d := range dirs {
		if err := os.MkdirAll(filepath.Join(root, d), 0o755); err != nil {
			return err
		}
	}
	if err := os.Chmod(filepath.Join(root, "private/var/tmp"), 0o777|os.ModeSticky); err != nil {
		return err
	}
	if err := os.Chmod(filepath.Join(root, "private/tmp"), 0o777|os.ModeSticky); err != nil && !os.IsNotExist(err) {
		return err
	}
	// Skip macOS Setup Assistant
	if err := os.WriteFile(filepath.Join(root, "private/var/db/.AppleSetupDone"), nil, 0o644); err != nil {
		return err
	}
	// Symlink timezone to UTC
	tz := filepath.Join(root, "private/var/db/timezone/localtime")
	_ = os.Remove(tz)
	_ = os.Symlink("/usr/share/zoneinfo/UTC", tz)

	// Firmlinks inside /System/Volumes/Data pointing back to the unified rootfs
	dataLinks := []string{"Users", "Applications", "Library", "private", "opt"}
	for _, name := range dataLinks {
		dst := filepath.Join(root, "System/Volumes/Data", name)
		if _, err := os.Lstat(dst); os.IsNotExist(err) {
			if err := os.Symlink("/"+name, dst); err != nil {
				return err
			}
		}
	}
	fmt.Printf("macOS rootfs layout prepared in %s\n", root)
	return nil
}

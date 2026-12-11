// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"flag"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	apfs "github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"

	"idroid/tools/fwprep/aea"
)

type image struct {
	path   string
	file   *os.File
	source io.ReaderAt
	size   int64
}

var workers = runtime.NumCPU()

func openImage(path string) (*image, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	info, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, err
	}
	img := &image{path: path, file: f, source: f, size: info.Size()}
	magic := make([]byte, 4)
	if _, err := f.ReadAt(magic, 0); err == nil && string(magic) == "AEA1" {
		key, err := archiveKey(f, info.Size(), path+".key")
		if err != nil {
			f.Close()
			return nil, err
		}
		r, err := aea.NewReader(f, info.Size(), key, (workers*8+32)<<20)
		if err != nil {
			f.Close()
			return nil, fmt.Errorf("%s: %w", path, err)
		}
		img.source, img.size = r, r.Size()
	}
	return img, nil
}

func (img *image) reader() (*apfs.Reader, error) {
	r, err := apfs.OpenReader(img.source, img.size)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", img.path, err)
	}
	return r, nil
}

func (img *image) Close() error {
	if img.file != nil {
		return img.file.Close()
	}
	return nil
}

func archiveKey(f io.ReaderAt, size int64, keyFile string) ([]byte, error) {
	md, err := aea.ReadMetadata(f, size)
	if err != nil {
		return nil, err
	}
	if pem, err := os.ReadFile(keyFile); err == nil && len(pem) > 0 {
		if key, err := md.SymmetricKey(pem); err == nil {
			return key, nil
		}
	}
	keys, err := md.GetPrivateKey(nil)
	if err != nil {
		return nil, err
	}
	for _, pem := range keys {
		key, err := md.SymmetricKey(pem)
		if err != nil {
			return nil, err
		}
		_ = os.WriteFile(keyFile, pem, 0o600)
		return key, nil
	}
	return nil, fmt.Errorf("no private key for AEA archive")
}

func lsCmd(args []string) error {
	if len(args) < 1 {
		usage()
	}
	img, err := openImage(args[0])
	if err != nil {
		return err
	}
	defer img.Close()
	r, err := img.reader()
	if err != nil {
		return err
	}
	path := ""
	if len(args) > 1 {
		path = args[1]
	}
	dir, err := r.Lookup(path)
	if err != nil {
		return err
	}
	entries, err := r.ReadDirID(dir.ID)
	if err != nil {
		return err
	}
	for _, e := range entries {
		f, err := r.OpenFileID(e.ID)
		if err != nil {
			fmt.Printf("?          %12s %s (%v)\n", "", e.Name, err)
			continue
		}
		fmt.Printf("%-11v %12d %s\n", f.Mode, f.Size, e.Name)
	}
	return nil
}

type fileJob struct {
	id        uint64
	path, rel string
}

type dirMode struct {
	path string
	mode fs.FileMode
}

type extractor struct {
	img   *image
	skip  func(rel string) bool
	jobs  chan fileJob
	first map[uint64]string
	links [][2]string
	dirs  []dirMode
	files atomic.Int64
	bytes atomic.Int64
}

func extractAPFS(img *image, from, dest string, skip func(string) bool) error {
	walker, err := img.reader()
	if err != nil {
		return err
	}
	top, err := walker.Lookup(from)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(dest, 0o755); err != nil {
		return err
	}
	e := &extractor{
		img:   img,
		skip:  skip,
		jobs:  make(chan fileJob, 4096),
		first: map[uint64]string{},
	}
	done := make(chan struct{})
	t0 := time.Now()
	go func() {
		ticker := time.NewTicker(2 * time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-done:
				return
			case <-ticker.C:
				b := e.bytes.Load()
				fmt.Printf("  extracted %d files (%.1f MiB, %.1fs)\n",
					e.files.Load(), float64(b)/(1<<20), time.Since(t0).Seconds())
			}
		}
	}()

	var wg sync.WaitGroup
	var failOnce sync.Once
	var failure error
	stop := make(chan struct{})
	fail := func(err error) {
		failOnce.Do(func() {
			failure = err
			close(stop)
		})
	}
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			r, err := img.reader()
			if err != nil {
				fail(err)
				return
			}
			buf := make([]byte, 1<<20)
			for job := range e.jobs {
				select {
				case <-stop:
					continue
				default:
				}
				if err := e.file(r, buf, job); err != nil {
					fail(err)
				}
			}
		}()
	}
	walkErr := e.dir(walker, top.ID, dest, "", stop)
	close(e.jobs)
	wg.Wait()
	if walkErr != nil && failure == nil {
		failure = walkErr
	}
	if failure == nil {
		failure = e.finish()
	}
	close(done)
	fmt.Printf("done: %d files, %.1f MiB in %.1fs\n",
		e.files.Load(), float64(e.bytes.Load())/(1<<20), time.Since(t0).Seconds())
	return failure
}

func (e *extractor) dir(r *apfs.Reader, id uint64, dest, rel string, stop <-chan struct{}) error {
	select {
	case <-stop:
		return nil
	default:
	}
	entries, err := r.ReadDirID(id)
	if err != nil {
		return fmt.Errorf("%s: %w", rel, err)
	}
	for _, ent := range entries {
		childRel := ent.Name
		if rel != "" {
			childRel = rel + "/" + ent.Name
		}
		if e.skip != nil && e.skip(childRel) {
			continue
		}
		if strings.ContainsAny(ent.Name, "/\x00") || ent.Name == "." || ent.Name == ".." {
			return fmt.Errorf("unsafe name %q in %s", ent.Name, rel)
		}
		path := filepath.Join(dest, ent.Name)
		switch ent.Type {
		case uint16(types.DT_DIR):
			f, err := r.OpenFileID(ent.ID)
			if err != nil {
				return fmt.Errorf("%s: %w", childRel, err)
			}
			if err := os.Mkdir(path, 0o755); err != nil && !os.IsExist(err) {
				return err
			}
			e.dirs = append(e.dirs, dirMode{path, unixMode(f.Mode) | 0o700})
			if err := e.dir(r, ent.ID, path, childRel, stop); err != nil {
				return err
			}
		case uint16(types.DT_LNK):
			target, err := r.Readlink(ent.ID)
			if err != nil {
				return fmt.Errorf("%s: %w", childRel, err)
			}
			_ = os.Remove(path)
			if err := os.Symlink(target, path); err != nil {
				return err
			}
		case uint16(types.DT_REG):
			if first, ok := e.first[ent.ID]; ok {
				e.links = append(e.links, [2]string{first, path})
				continue
			}
			e.first[ent.ID] = path
			select {
			case e.jobs <- fileJob{ent.ID, path, childRel}:
			case <-stop:
				return nil
			}
		default:
		}
	}
	return nil
}

func (e *extractor) file(r *apfs.Reader, buf []byte, job fileJob) error {
	f, err := r.OpenFileID(job.id)
	if err != nil {
		return fmt.Errorf("%s: %w", job.rel, err)
	}
	out, err := os.OpenFile(job.path, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	for off := int64(0); off < f.Size; {
		n := min(int64(len(buf)), f.Size-off)
		if _, err := f.ReadAt(buf[:n], off); err != nil && err != io.EOF {
			out.Close()
			return fmt.Errorf("%s: %w", job.rel, err)
		}
		if _, err := out.Write(buf[:n]); err != nil {
			out.Close()
			return err
		}
		off += n
		e.bytes.Add(n)
	}
	if err := out.Close(); err != nil {
		return err
	}
	if err := os.Chmod(job.path, unixMode(f.Mode)|0o600); err != nil {
		return err
	}
	e.files.Add(1)
	return nil
}

func (e *extractor) finish() error {
	for _, l := range e.links {
		_ = os.Remove(l[1])
		if err := os.Link(l[0], l[1]); err != nil {
			if err := copyFile(l[0], l[1]); err != nil {
				return err
			}
		}
	}
	for i := len(e.dirs) - 1; i >= 0; i-- {
		if err := os.Chmod(e.dirs[i].path, e.dirs[i].mode); err != nil {
			return err
		}
	}
	return nil
}

func unixMode(m fs.FileMode) fs.FileMode {
	return m.Perm() | (m & fs.ModeSticky)
}

func copyFile(from, to string) error {
	in, err := os.Open(from)
	if err != nil {
		return err
	}
	defer in.Close()
	info, err := in.Stat()
	if err != nil {
		return err
	}
	out, err := os.OpenFile(to, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, info.Mode().Perm()|0o600)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		out.Close()
		return err
	}
	if err := out.Close(); err != nil {
		return err
	}
	return os.Chmod(to, info.Mode().Perm())
}

func extractCmd(args []string) error {
	fl := flag.NewFlagSet("extract", flag.ExitOnError)
	skipArg := fl.String("skip", "", "comma-separated relative path prefixes to skip")
	_ = fl.Parse(args)
	if fl.NArg() < 2 {
		usage()
	}
	var prefixes []string
	for _, s := range strings.Split(*skipArg, ",") {
		s = strings.TrimSpace(strings.Trim(s, "/"))
		if s != "" {
			prefixes = append(prefixes, s)
		}
	}
	skip := func(rel string) bool {
		if rel == ".file" {
			return true
		}
		for _, p := range prefixes {
			if rel == p || strings.HasPrefix(rel, p+"/") {
				return true
			}
		}
		return false
	}
	img, err := openImage(fl.Arg(0))
	if err != nil {
		return err
	}
	defer img.Close()
	from := ""
	if fl.NArg() > 2 {
		from = fl.Arg(2)
	}
	return extractAPFS(img, from, fl.Arg(1), skip)
}

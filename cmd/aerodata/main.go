// Command aerodata downloads the OurAirports data set (public domain) and
// compiles it into the aviation data file the launcher's map overlay reads.
// It runs at build time (build.sh and the Dockerfile), so the launcher never
// downloads anything for the map.
//
// Usage:
//
//	aerodata -out static/aero                 # download and compile
//	aerodata -src ./csv -out static/aero      # compile already-downloaded CSVs
package main

import (
	"bytes"
	"context"
	"flag"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"time"

	"github.com/szpajder/dumphfdl/ubersdr_iq/internal/aero"
)

const defaultBase = "https://davidmegginson.github.io/ourairports-data/"

var files = []string{"airports", "runways", "airport-frequencies", "navaids", "countries", "regions"}

func main() {
	out := flag.String("out", "static/aero", "directory to write "+aero.FileName+" into")
	src := flag.String("src", "", "read <name>.csv from this directory instead of downloading")
	base := flag.String("base", defaultBase, "base URL of the OurAirports CSV files")
	flag.Parse()
	log.SetFlags(0)
	log.SetPrefix("aerodata: ")

	data := map[string][]byte{}
	for _, name := range files {
		var b []byte
		var err error
		if *src != "" {
			b, err = os.ReadFile(filepath.Join(*src, name+".csv"))
		} else {
			b, err = download(*base + name + ".csv")
		}
		if err != nil {
			log.Fatalf("%s.csv: %v", name, err)
		}
		log.Printf("%s.csv: %d bytes", name, len(b))
		data[name] = b
	}

	source := *base
	if *src != "" {
		source = "local CSV files"
	}
	d, err := aero.Build(aero.Sources{
		Airports:    bytes.NewReader(data["airports"]),
		Runways:     bytes.NewReader(data["runways"]),
		Frequencies: bytes.NewReader(data["airport-frequencies"]),
		Navaids:     bytes.NewReader(data["navaids"]),
		Countries:   bytes.NewReader(data["countries"]),
		Regions:     bytes.NewReader(data["regions"]),
	}, "OurAirports ("+source+")")
	if err != nil {
		log.Fatal(err)
	}
	path, err := d.Save(*out)
	if err != nil {
		log.Fatal(err)
	}
	st, _ := os.Stat(path)
	var size int64
	if st != nil {
		size = st.Size()
	}
	log.Printf("wrote %s (%d bytes): %d airports, %d runways, %d frequencies, %d navaids",
		path, size, len(d.Airports), len(d.Runways), len(d.Frequencies), len(d.Navaids))
}

func download(url string) ([]byte, error) {
	var lastErr error
	for attempt := 1; attempt <= 3; attempt++ {
		b, err := get(url)
		if err == nil {
			return b, nil
		}
		lastErr = err
		log.Printf("%s: attempt %d failed: %v", url, attempt, err)
		time.Sleep(time.Duration(attempt) * 2 * time.Second)
	}
	return nil, lastErr
}

func get(url string) ([]byte, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Minute)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, url, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", "hfdl-launcher-aerodata/1")
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close() //nolint:errcheck
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("HTTP %s", resp.Status)
	}
	return io.ReadAll(io.LimitReader(resp.Body, 256<<20))
}

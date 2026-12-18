package main

import (
	"compress/gzip"
	"encoding/json"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/szpajder/dumphfdl/ubersdr_iq/internal/aero"
)

// Aviation map overlay: airports, runways, airport frequencies and navaids.
//
// The data file is compiled at build time (cmd/aerodata, run by build.sh and
// the Dockerfile) into <static>/aero/aero.gob.gz. It is loaded in the
// background at startup so the dashboard is not held up, and the map asks
// for one viewport at a time so the browser never holds the whole world.
//
//	GET /aero/status                  — {"loaded":bool, "generated":..., counts, "error":...}
//	GET /aero/features?bbox=w,s,e,n&airports=large,medium,...&runways=1&navaids=vor,dme,ndb
//	GET /aero/airport?id=EGLL          — airport with runways, frequencies, navaids (ident or any code)
//	GET /aero/navaid?id=12345          — one navaid
//	GET /aero/search?q=heathrow        — airports by code or name, navaids by ident

// Per-response caps. The client gates the dense layers by zoom as well; these
// stop a world-wide view with everything ticked from sending megabytes.
const (
	aeroMaxAirports = 4000
	aeroMaxRunways  = 6000
	aeroMaxNavaids  = 3000
	aeroMaxSearch   = 25
)

type aeroState struct {
	mu    sync.RWMutex
	ix    *aero.Index
	err   string
	path  string
	ready bool
}

func (s *aeroState) get() (*aero.Index, string, bool) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.ix, s.err, s.ready
}

func (s *aeroState) load() {
	t0 := time.Now()
	d, err := aero.LoadFile(s.path)
	s.mu.Lock()
	defer s.mu.Unlock()
	s.ready = true
	if err != nil {
		if os.IsNotExist(err) {
			s.err = "aviation data not installed (run ./build.sh aero)"
		} else {
			s.err = err.Error()
		}
		log.Printf("aero: %s: %v", s.path, err)
		return
	}
	s.ix = aero.NewIndex(d)
	log.Printf("aero: loaded %d airports, %d runways, %d frequencies, %d navaids (data from %s) in %v",
		len(d.Airports), len(d.Runways), len(d.Frequencies), len(d.Navaids),
		d.Generated.Format("2006-01-02"), time.Since(t0).Round(time.Millisecond))
}

// writeJSONGzip writes v as JSON, gzip-compressed when the client accepts it.
// A busy viewport is a few hundred kilobytes of repetitive JSON that
// compresses about tenfold.
func writeJSONGzip(w http.ResponseWriter, r *http.Request, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Vary", "Accept-Encoding")
	if strings.Contains(r.Header.Get("Accept-Encoding"), "gzip") {
		w.Header().Set("Content-Encoding", "gzip")
		zw, _ := gzip.NewWriterLevel(w, gzip.BestSpeed) //nolint:errcheck // level is valid
		defer zw.Close()                                //nolint:errcheck
		json.NewEncoder(zw).Encode(v)                   //nolint:errcheck,gosec
		return
	}
	json.NewEncoder(w).Encode(v) //nolint:errcheck,gosec
}

func parseBBox(s string) (aero.BBox, bool) {
	p := strings.Split(s, ",")
	if len(p) != 4 {
		return aero.BBox{}, false
	}
	var v [4]float64
	for i := range p {
		f, err := strconv.ParseFloat(strings.TrimSpace(p[i]), 64)
		if err != nil || f != f || f > 1e4 || f < -1e4 {
			return aero.BBox{}, false
		}
		v[i] = f
	}
	bb := aero.BBox{W: v[0], S: v[1], E: v[2], N: v[3]}
	if bb.E < bb.W || bb.N < bb.S {
		return aero.BBox{}, false
	}
	return bb, true
}

func registerAeroRoutes(mux *http.ServeMux, staticDir string) {
	st := &aeroState{path: filepath.Join(staticDir, "aero", aero.FileName)}
	if staticDir == "" {
		st.ready, st.err = true, "no static directory configured"
	} else {
		go st.load()
	}

	// ready returns the index, or answers 503 and returns nil.
	ready := func(w http.ResponseWriter) *aero.Index {
		ix, errStr, done := st.get()
		if ix != nil {
			return ix
		}
		msg := "aviation data loading"
		if done {
			msg = errStr
		}
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusServiceUnavailable)
		json.NewEncoder(w).Encode(map[string]string{"error": msg}) //nolint:errcheck,gosec
		return nil
	}

	mux.HandleFunc("/aero/status", func(w http.ResponseWriter, r *http.Request) {
		ix, errStr, done := st.get()
		out := map[string]any{"loaded": ix != nil, "loading": !done}
		if errStr != "" {
			out["error"] = errStr
		}
		if ix != nil {
			out["generated"] = ix.D.Generated
			out["source"] = ix.D.Source
			out["airports"] = len(ix.D.Airports)
			out["runways"] = len(ix.D.Runways)
			out["frequencies"] = len(ix.D.Frequencies)
			out["navaids"] = len(ix.D.Navaids)
		}
		writeJSONGzip(w, r, out)
	})

	mux.HandleFunc("/aero/features", func(w http.ResponseWriter, r *http.Request) {
		ix := ready(w)
		if ix == nil {
			return
		}
		qs := r.URL.Query()
		bb, ok := parseBBox(qs.Get("bbox"))
		if !ok {
			http.Error(w, `{"error":"bbox=west,south,east,north required"}`, http.StatusBadRequest)
			return
		}
		q := aero.Query{
			BBox:        bb,
			Runways:     qs.Get("runways") == "1",
			MaxAirports: aeroMaxAirports,
			MaxRunways:  aeroMaxRunways,
			MaxNavaids:  aeroMaxNavaids,
		}
		for _, t := range strings.Split(qs.Get("airports"), ",") {
			for i, name := range aero.TypeNames {
				if t == name {
					q.AirportTypes[i] = true
				}
			}
		}
		for _, c := range strings.Split(qs.Get("navaids"), ",") {
			for i, name := range aero.NavCatNames {
				if c == name {
					q.NavCats[i] = true
				}
			}
		}
		writeJSONGzip(w, r, ix.Query(q))
	})

	mux.HandleFunc("/aero/airport", func(w http.ResponseWriter, r *http.Request) {
		ix := ready(w)
		if ix == nil {
			return
		}
		a, ok := ix.Airport(r.URL.Query().Get("id"))
		if !ok {
			http.Error(w, `{"error":"airport not found"}`, http.StatusNotFound)
			return
		}
		writeJSONGzip(w, r, a)
	})

	mux.HandleFunc("/aero/navaid", func(w http.ResponseWriter, r *http.Request) {
		ix := ready(w)
		if ix == nil {
			return
		}
		id, err := strconv.Atoi(r.URL.Query().Get("id"))
		n, ok := ix.Navaid(id)
		if err != nil || !ok {
			http.Error(w, `{"error":"navaid not found"}`, http.StatusNotFound)
			return
		}
		writeJSONGzip(w, r, n)
	})

	mux.HandleFunc("/aero/search", func(w http.ResponseWriter, r *http.Request) {
		ix := ready(w)
		if ix == nil {
			return
		}
		writeJSONGzip(w, r, ix.Search(r.URL.Query().Get("q"), aeroMaxSearch))
	})

	// The compiled data file sits under the static directory; keep the file
	// server from handing out the raw file.
	mux.HandleFunc("/aero/", func(w http.ResponseWriter, r *http.Request) {
		http.NotFound(w, r)
	})
}

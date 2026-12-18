package aero

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

func testIndex() *Index {
	return NewIndex(&Dataset{
		Version: FormatVersion,
		Airports: []Airport{
			{Ident: "EGLL", ICAO: "EGLL", IATA: "LHR", Type: TypeLarge, Name: "London Heathrow Airport", Lat: 51.47, Lon: -0.4614, Municipality: "London", Country: "GB"},
			{Ident: "NZAA", ICAO: "NZAA", IATA: "AKL", Type: TypeLarge, Name: "Auckland International Airport", Lat: -37.008, Lon: 174.792, Country: "NZ"},
			{Ident: "PHNL", ICAO: "PHNL", IATA: "HNL", Type: TypeLarge, Name: "Daniel K Inouye International Airport", Lat: 21.32, Lon: -157.92, Country: "US"},
			{Ident: "GB-0001", Type: TypeSmall, Name: "Farm Strip", Lat: 51.5, Lon: -0.5, Country: "GB"},
		},
		Runways: []Runway{
			{Airport: "EGLL", LengthFt: 12799, LE: RunwayEnd{Ident: "09L", Lat: 51.4775, Lon: -0.4850, HasPos: true}, HE: RunwayEnd{Ident: "27R", Lat: 51.4776, Lon: -0.4333, HasPos: true}},
		},
		Frequencies: []Frequency{{Airport: "EGLL", Type: "TWR", MHz: 118.5}, {Airport: "EGLL", Type: "ATIS", MHz: 128.075}},
		Navaids:     []Navaid{{ID: 1, Ident: "LON", Name: "London", Type: "VOR-DME", Category: NavVOR, Lat: 51.48, Lon: -0.46, Airport: "EGLL"}},
		Countries:   map[string]string{"GB": "United Kingdom"},
	})
}

func TestQueryTypesAndCaps(t *testing.T) {
	ix := testIndex()
	q := Query{BBox: BBox{W: -2, S: 50, E: 2, N: 53}, Runways: true}
	q.AirportTypes[TypeLarge] = true
	q.NavCats[NavVOR] = true
	r := ix.Query(q)
	if len(r.Airports) != 1 || r.Airports[0][0] != "EGLL" {
		t.Fatalf("airports = %v, want only EGLL", r.Airports)
	}
	if len(r.Runways) != 1 || len(r.Navaids) != 1 {
		t.Fatalf("runways %d navaids %d, want 1 and 1", len(r.Runways), len(r.Navaids))
	}
	q.AirportTypes[TypeSmall] = true
	q.MaxAirports = 1
	r = ix.Query(q)
	if len(r.Airports) != 1 || r.Airports[0][0] != "EGLL" || !r.Truncated.Airports {
		t.Fatalf("capped query = %v truncated=%v, want EGLL kept and truncated", r.Airports, r.Truncated.Airports)
	}
}

// A viewport across the antimeridian, scrolled onto the eastern world copy,
// must return Honolulu with its longitude moved onto that copy.
func TestQueryWrapsLongitude(t *testing.T) {
	ix := testIndex()
	q := Query{BBox: BBox{W: 170, S: -50, E: 210, N: 30}}
	q.AirportTypes[TypeLarge] = true
	r := ix.Query(q)
	got := map[string]float64{}
	for _, a := range r.Airports {
		got[a[0].(string)] = a[4].(float64)
	}
	if lon, ok := got["PHNL"]; !ok || lon < 202 || lon > 203 {
		t.Fatalf("PHNL lon = %v (present %v), want about 202.08", lon, ok)
	}
	if lon, ok := got["NZAA"]; !ok || lon < 174 || lon > 175 {
		t.Fatalf("NZAA lon = %v (present %v), want about 174.79", lon, ok)
	}
	if _, ok := got["EGLL"]; ok {
		t.Fatal("EGLL returned for a Pacific viewport")
	}
}

func TestAirportDetailAndSearch(t *testing.T) {
	ix := testIndex()
	a, ok := ix.Airport("lhr")
	if !ok || a.Ident != "EGLL" || a.CountryName != "United Kingdom" {
		t.Fatalf("lookup by IATA: %+v %v", a, ok)
	}
	if len(a.Runways) != 1 || len(a.Navaids) != 1 || len(a.Frequencies) != 2 || a.Frequencies[0].Type != "ATIS" {
		t.Fatalf("detail = %+v", a)
	}
	hits := ix.Search("heathrow", 10)
	if len(hits) != 1 || hits[0].ID != "EGLL" {
		t.Fatalf("search heathrow = %+v", hits)
	}
	hits = ix.Search("LON", 10)
	if len(hits) == 0 || hits[0].Kind != "navaid" {
		t.Fatalf("search LON = %+v, want the navaid first", hits)
	}
}

// Runs against a real compiled data file when AERO_DATA points at one.
func TestRealDataset(t *testing.T) {
	dir := os.Getenv("AERO_DATA")
	if dir == "" {
		t.Skip("AERO_DATA not set")
	}
	t0 := time.Now()
	d, err := LoadFile(filepath.Join(dir, FileName))
	if err != nil {
		t.Fatal(err)
	}
	ix := NewIndex(d)
	t.Logf("load+index %v: %d airports", time.Since(t0), len(d.Airports))
	q := Query{BBox: BBox{W: -540, S: -90, E: 540, N: 90}, Runways: true, MaxAirports: 4000, MaxRunways: 6000, MaxNavaids: 3000}
	for i := range q.AirportTypes {
		q.AirportTypes[i] = true
	}
	for i := range q.NavCats {
		q.NavCats[i] = true
	}
	t0 = time.Now()
	r := ix.Query(q)
	t.Logf("world query %v: %d airports %d runways %d navaids", time.Since(t0), len(r.Airports), len(r.Runways), len(r.Navaids))
	if a, ok := ix.Airport("EGLL"); !ok || len(a.Runways) < 2 || len(a.Frequencies) == 0 {
		t.Fatalf("EGLL detail = %+v", a)
	}
	t0 = time.Now()
	hits := ix.Search("kennedy", 20)
	t.Logf("search %v: %d hits, first %+v", time.Since(t0), len(hits), hits[0])
}

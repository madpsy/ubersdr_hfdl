package aero

import (
	"math"
	"sort"
	"strconv"
	"strings"
)

const (
	gridW = 360
	gridH = 180
)

// Index answers map queries over a Dataset. It is read-only after NewIndex
// and safe for concurrent use.
type Index struct {
	D *Dataset

	airportByIdent   map[string]int32
	airportsByCode   map[string][]int32 // ident, ICAO, GPS, IATA and local codes, upper case
	runwaysByAirport map[string][]int32
	freqsByAirport   map[string][]int32
	navaidByID       map[int]int32
	navaidsByIdent   map[string][]int32
	navaidsByAirport map[string][]int32
	airportText      []string // upper-case name, municipality and keywords, for search

	apGrid  [][]int32
	rwGrid  [][]int32 // drawable runways, by their LE threshold
	navGrid [][]int32
}

func cellOf(lat, lon float64) int {
	y := int(math.Floor(lat + 90))
	x := int(math.Floor(lon + 180))
	if y < 0 {
		y = 0
	} else if y >= gridH {
		y = gridH - 1
	}
	if x < 0 {
		x = 0
	} else if x >= gridW {
		x = gridW - 1
	}
	return y*gridW + x
}

// NewIndex builds the lookup tables and spatial grids for d.
func NewIndex(d *Dataset) *Index {
	ix := &Index{
		D:                d,
		airportByIdent:   make(map[string]int32, len(d.Airports)),
		airportsByCode:   make(map[string][]int32, len(d.Airports)*2),
		runwaysByAirport: make(map[string][]int32, len(d.Airports)),
		freqsByAirport:   make(map[string][]int32),
		navaidByID:       make(map[int]int32, len(d.Navaids)),
		navaidsByIdent:   make(map[string][]int32, len(d.Navaids)),
		navaidsByAirport: make(map[string][]int32),
		airportText:      make([]string, len(d.Airports)),
		apGrid:           make([][]int32, gridW*gridH),
		rwGrid:           make([][]int32, gridW*gridH),
		navGrid:          make([][]int32, gridW*gridH),
	}
	for i := range d.Airports {
		a := &d.Airports[i]
		n := int32(i)
		ix.airportByIdent[a.Ident] = n
		added := map[string]bool{}
		for _, c := range []string{a.Ident, a.ICAO, a.GPS, a.IATA, a.Local} {
			c = strings.ToUpper(c)
			if c != "" && !added[c] {
				added[c] = true
				ix.airportsByCode[c] = append(ix.airportsByCode[c], n)
			}
		}
		ix.airportText[i] = strings.ToUpper(a.Name + " | " + a.Municipality + " | " + a.Keywords)
		c := cellOf(a.Lat, a.Lon)
		ix.apGrid[c] = append(ix.apGrid[c], n)
	}
	for i := range d.Runways {
		r := &d.Runways[i]
		ix.runwaysByAirport[r.Airport] = append(ix.runwaysByAirport[r.Airport], int32(i))
		if r.Drawable() {
			c := cellOf(r.LE.Lat, r.LE.Lon)
			ix.rwGrid[c] = append(ix.rwGrid[c], int32(i))
		}
	}
	for i := range d.Frequencies {
		f := &d.Frequencies[i]
		ix.freqsByAirport[f.Airport] = append(ix.freqsByAirport[f.Airport], int32(i))
	}
	for i := range d.Navaids {
		nv := &d.Navaids[i]
		ix.navaidByID[nv.ID] = int32(i)
		ix.navaidsByIdent[strings.ToUpper(nv.Ident)] = append(ix.navaidsByIdent[strings.ToUpper(nv.Ident)], int32(i))
		if nv.Airport != "" {
			ix.navaidsByAirport[nv.Airport] = append(ix.navaidsByAirport[nv.Airport], int32(i))
		}
		c := cellOf(nv.Lat, nv.Lon)
		ix.navGrid[c] = append(ix.navGrid[c], int32(i))
	}
	return ix
}

// BBox is a map viewport in degrees. W and E may lie outside ±180 when the
// map has scrolled onto a neighbouring copy of the world; results come back
// with longitudes moved onto that copy so they draw where the user is looking.
type BBox struct{ W, S, E, N float64 }

// Query selects what to return for a viewport.
type Query struct {
	BBox
	AirportTypes [numTypes]bool
	Runways      bool
	NavCats      [numNavCats]bool
	MaxAirports  int
	MaxRunways   int
	MaxNavaids   int
}

// Result is the compact viewport answer the map draws from. Rows are arrays,
// not objects, because a busy viewport holds thousands of them:
//
//	airports: [ident, code, type, lat, lon, name, iata, scheduled(0/1)]
//	runways:  [airportIdent, leIdent, heIdent, leLat, leLon, heLat, heLon, lengthFt, widthFt, surface, lighted(0/1)]
//	navaids:  [id, ident, category, type, lat, lon, freqKHz, name]
type Result struct {
	Airports  [][]any `json:"airports"`
	Runways   [][]any `json:"runways"`
	Navaids   [][]any `json:"navaids"`
	Truncated struct {
		Airports bool `json:"airports"`
		Runways  bool `json:"runways"`
		Navaids  bool `json:"navaids"`
	} `json:"truncated"`
}

func r5(v float64) float64 { return math.Round(v*1e5) / 1e5 }

func b2i(b bool) int {
	if b {
		return 1
	}
	return 0
}

type hit struct {
	i     int32
	shift float64 // degrees added to longitudes to land in the viewport's world copy
}

// scan returns the grid entries inside bb, sorted by index (which is
// importance order), keeping those keep accepts.
func scan(grid [][]int32, bb BBox, pos func(int32) (float64, float64), keep func(int32) bool) []hit {
	if bb.S > bb.N {
		return nil
	}
	y0 := int(math.Floor(math.Max(bb.S, -90) + 90))
	y1 := int(math.Floor(math.Min(bb.N, 90) + 90))
	if y1 >= gridH {
		y1 = gridH - 1
	}
	whole := bb.E-bb.W >= 360
	var cols []int
	if whole {
		cols = make([]int, gridW)
		for i := range cols {
			cols[i] = i
		}
	} else {
		var seen [gridW]bool
		for cc := int(math.Floor(bb.W)); cc <= int(math.Floor(bb.E)); cc++ {
			col := ((cc+180)%gridW + gridW) % gridW
			if !seen[col] {
				seen[col] = true
				cols = append(cols, col)
			}
		}
	}
	var out []hit
	for y := y0; y <= y1; y++ {
		for _, x := range cols {
			for _, i := range grid[y*gridW+x] {
				lat, lon := pos(i)
				if lat < bb.S || lat > bb.N {
					continue
				}
				shift := 0.0
				if !whole {
					l := bb.W + math.Mod(math.Mod(lon-bb.W, 360)+360, 360)
					if l > bb.E {
						continue
					}
					shift = l - lon
				}
				if keep != nil && !keep(i) {
					continue
				}
				out = append(out, hit{i, shift})
			}
		}
	}
	sort.Slice(out, func(a, b int) bool { return out[a].i < out[b].i })
	return out
}

// Query returns what lies in the viewport, most important first, capped.
func (ix *Index) Query(q Query) *Result {
	d := ix.D
	res := &Result{Airports: [][]any{}, Runways: [][]any{}, Navaids: [][]any{}}

	anyType := false
	for _, t := range q.AirportTypes {
		anyType = anyType || t
	}
	if anyType {
		hits := scan(ix.apGrid, q.BBox,
			func(i int32) (float64, float64) { return d.Airports[i].Lat, d.Airports[i].Lon },
			func(i int32) bool { return q.AirportTypes[d.Airports[i].Type] })
		if q.MaxAirports > 0 && len(hits) > q.MaxAirports {
			hits, res.Truncated.Airports = hits[:q.MaxAirports], true
		}
		for _, h := range hits {
			a := &d.Airports[h.i]
			res.Airports = append(res.Airports, []any{
				a.Ident, a.Code(), a.Type, r5(a.Lat), r5(a.Lon + h.shift), a.Name, a.IATA, b2i(a.Scheduled),
			})
		}
	}

	if q.Runways {
		hits := scan(ix.rwGrid, q.BBox,
			func(i int32) (float64, float64) { return d.Runways[i].LE.Lat, d.Runways[i].LE.Lon },
			func(i int32) bool {
				ai, ok := ix.airportByIdent[d.Runways[i].Airport]
				return ok && d.Airports[ai].Type != TypeClosed
			})
		if q.MaxRunways > 0 && len(hits) > q.MaxRunways {
			hits, res.Truncated.Runways = hits[:q.MaxRunways], true
		}
		for _, h := range hits {
			r := &d.Runways[h.i]
			res.Runways = append(res.Runways, []any{
				r.Airport, r.LE.Ident, r.HE.Ident,
				r5(r.LE.Lat), r5(r.LE.Lon + h.shift), r5(r.HE.Lat), r5(r.HE.Lon + h.shift),
				r.LengthFt, r.WidthFt, r.Surface, b2i(r.Lighted),
			})
		}
	}

	anyNav := false
	for _, c := range q.NavCats {
		anyNav = anyNav || c
	}
	if anyNav {
		hits := scan(ix.navGrid, q.BBox,
			func(i int32) (float64, float64) { return d.Navaids[i].Lat, d.Navaids[i].Lon },
			func(i int32) bool { return q.NavCats[d.Navaids[i].Category] })
		if q.MaxNavaids > 0 && len(hits) > q.MaxNavaids {
			hits, res.Truncated.Navaids = hits[:q.MaxNavaids], true
		}
		for _, h := range hits {
			n := &d.Navaids[h.i]
			res.Navaids = append(res.Navaids, []any{
				n.ID, n.Ident, NavCatNames[n.Category], n.Type, r5(n.Lat), r5(n.Lon + h.shift), n.FreqKHz, n.Name,
			})
		}
	}
	return res
}

// ---- Details ---------------------------------------------------------------

// RunwayEndInfo is one runway threshold in an airport detail answer.
type RunwayEndInfo struct {
	Ident       string   `json:"ident,omitempty"`
	Lat         *float64 `json:"lat,omitempty"`
	Lon         *float64 `json:"lon,omitempty"`
	ElevFt      *int32   `json:"elevation_ft,omitempty"`
	HeadingT    *float32 `json:"heading_true,omitempty"`
	DisplacedFt *int32   `json:"displaced_threshold_ft,omitempty"`
}

// RunwayInfo is one runway in an airport detail answer.
type RunwayInfo struct {
	LengthFt int32         `json:"length_ft,omitempty"`
	WidthFt  int32         `json:"width_ft,omitempty"`
	Surface  string        `json:"surface,omitempty"`
	Lighted  bool          `json:"lighted"`
	LE       RunwayEndInfo `json:"le"`
	HE       RunwayEndInfo `json:"he"`
}

// FrequencyInfo is one airport radio frequency.
type FrequencyInfo struct {
	Type string  `json:"type"`
	Desc string  `json:"desc,omitempty"`
	MHz  float64 `json:"mhz"`
}

// NavaidInfo is the full record of a navaid.
type NavaidInfo struct {
	ID          int      `json:"id"`
	Ident       string   `json:"ident"`
	Name        string   `json:"name"`
	Type        string   `json:"type"`
	Category    string   `json:"category"`
	FreqKHz     float64  `json:"frequency_khz,omitempty"`
	Lat         float64  `json:"lat"`
	Lon         float64  `json:"lon"`
	ElevFt      *int32   `json:"elevation_ft,omitempty"`
	Country     string   `json:"country,omitempty"`
	CountryName string   `json:"country_name,omitempty"`
	DMEFreqKHz  float64  `json:"dme_frequency_khz,omitempty"`
	DMEChannel  string   `json:"dme_channel,omitempty"`
	DMELat      *float64 `json:"dme_lat,omitempty"`
	DMELon      *float64 `json:"dme_lon,omitempty"`
	SlavedVar   *float64 `json:"slaved_variation_deg,omitempty"`
	MagVar      *float64 `json:"magnetic_variation_deg,omitempty"`
	Usage       string   `json:"usage,omitempty"`
	Power       string   `json:"power,omitempty"`
	Airport     string   `json:"airport,omitempty"`
	AirportCode string   `json:"airport_code,omitempty"`
	AirportName string   `json:"airport_name,omitempty"`
}

// AirportInfo is the full record of an airport with its runways,
// frequencies and associated navaids.
type AirportInfo struct {
	Ident        string          `json:"ident"`
	Code         string          `json:"code"`
	ICAO         string          `json:"icao,omitempty"`
	GPS          string          `json:"gps,omitempty"`
	IATA         string          `json:"iata,omitempty"`
	Local        string          `json:"local,omitempty"`
	Type         string          `json:"type"`
	TypeLabel    string          `json:"type_label"`
	Name         string          `json:"name"`
	Lat          float64         `json:"lat"`
	Lon          float64         `json:"lon"`
	ElevFt       *int32          `json:"elevation_ft,omitempty"`
	Continent    string          `json:"continent,omitempty"`
	Country      string          `json:"country,omitempty"`
	CountryName  string          `json:"country_name,omitempty"`
	Region       string          `json:"region,omitempty"`
	RegionName   string          `json:"region_name,omitempty"`
	Municipality string          `json:"municipality,omitempty"`
	Scheduled    bool            `json:"scheduled_service"`
	Home         string          `json:"home_link,omitempty"`
	Wiki         string          `json:"wikipedia_link,omitempty"`
	Keywords     string          `json:"keywords,omitempty"`
	Runways      []RunwayInfo    `json:"runways"`
	Frequencies  []FrequencyInfo `json:"frequencies"`
	Navaids      []NavaidInfo    `json:"navaids"`
}

func optI32(v int32, ok bool) *int32 {
	if !ok {
		return nil
	}
	return &v
}

func optF64(v float64, ok bool) *float64 {
	if !ok {
		return nil
	}
	return &v
}

func endInfo(e *RunwayEnd) RunwayEndInfo {
	ri := RunwayEndInfo{
		Ident:       e.Ident,
		ElevFt:      optI32(e.Elev, e.HasElev),
		DisplacedFt: optI32(e.DisplacedFt, e.HasDisplaced),
	}
	if e.HasPos {
		ri.Lat, ri.Lon = optF64(e.Lat, true), optF64(e.Lon, true)
	}
	if e.HasHeading {
		h := e.Heading
		ri.HeadingT = &h
	}
	return ri
}

func (ix *Index) navaidInfo(n *Navaid) NavaidInfo {
	ni := NavaidInfo{
		ID: n.ID, Ident: n.Ident, Name: n.Name, Type: n.Type, Category: NavCatNames[n.Category],
		FreqKHz: n.FreqKHz, Lat: n.Lat, Lon: n.Lon, ElevFt: optI32(n.Elev, n.HasElev),
		Country: n.Country, CountryName: ix.D.Countries[n.Country],
		DMEFreqKHz: n.DMEFreqKHz, DMEChannel: n.DMEChannel,
		SlavedVar: optF64(n.SlavedVar, n.HasSlaved), MagVar: optF64(n.MagVar, n.HasMagVar),
		Usage: n.Usage, Power: n.Power, Airport: n.Airport,
	}
	if n.HasDMEPos {
		ni.DMELat, ni.DMELon = optF64(n.DMELat, true), optF64(n.DMELon, true)
	}
	if ai, ok := ix.airportByIdent[n.Airport]; ok {
		a := &ix.D.Airports[ai]
		ni.AirportCode, ni.AirportName = a.Code(), a.Name
	}
	return ni
}

// Airport looks an airport up by OurAirports ident, or failing that by any of
// its codes (ICAO, GPS, IATA, local), preferring the most important match.
func (ix *Index) Airport(key string) (*AirportInfo, bool) {
	i, ok := ix.airportByIdent[key]
	if !ok {
		m := ix.airportsByCode[strings.ToUpper(strings.TrimSpace(key))]
		if len(m) == 0 {
			return nil, false
		}
		i = m[0]
	}
	a := &ix.D.Airports[i]
	info := &AirportInfo{
		Ident: a.Ident, Code: a.Code(), ICAO: a.ICAO, GPS: a.GPS, IATA: a.IATA, Local: a.Local,
		Type: TypeNames[a.Type], TypeLabel: TypeLabels[a.Type], Name: a.Name,
		Lat: a.Lat, Lon: a.Lon, ElevFt: optI32(a.Elev, a.HasElev),
		Continent: a.Continent, Country: a.Country, CountryName: ix.D.Countries[a.Country],
		Region: a.Region, RegionName: ix.D.Regions[a.Region], Municipality: a.Municipality,
		Scheduled: a.Scheduled, Home: a.Home, Wiki: a.Wiki, Keywords: a.Keywords,
		Runways: []RunwayInfo{}, Frequencies: []FrequencyInfo{}, Navaids: []NavaidInfo{},
	}
	for _, ri := range ix.runwaysByAirport[a.Ident] {
		r := &ix.D.Runways[ri]
		info.Runways = append(info.Runways, RunwayInfo{
			LengthFt: r.LengthFt, WidthFt: r.WidthFt, Surface: r.Surface, Lighted: r.Lighted,
			LE: endInfo(&r.LE), HE: endInfo(&r.HE),
		})
	}
	for _, fi := range ix.freqsByAirport[a.Ident] {
		f := &ix.D.Frequencies[fi]
		info.Frequencies = append(info.Frequencies, FrequencyInfo{Type: f.Type, Desc: f.Desc, MHz: f.MHz})
	}
	sort.SliceStable(info.Frequencies, func(i, j int) bool {
		return freqOrder(info.Frequencies[i].Type) < freqOrder(info.Frequencies[j].Type)
	})
	for _, ni := range ix.navaidsByAirport[a.Ident] {
		info.Navaids = append(info.Navaids, ix.navaidInfo(&ix.D.Navaids[ni]))
	}
	return info, true
}

// freqOrder puts the frequencies a listener looks for first at the top.
func freqOrder(t string) int {
	for i, k := range []string{"ATIS", "CLD", "DEL", "GND", "TWR", "APP", "DEP", "CTAF", "UNIC", "AFIS", "A/G", "RDO", "CNTR", "ACC"} {
		if strings.HasPrefix(t, k) {
			return i
		}
	}
	return 100
}

// Navaid looks a navaid up by its OurAirports id.
func (ix *Index) Navaid(id int) (*NavaidInfo, bool) {
	i, ok := ix.navaidByID[id]
	if !ok {
		return nil, false
	}
	ni := ix.navaidInfo(&ix.D.Navaids[i])
	return &ni, true
}

// SearchHit is one search result.
type SearchHit struct {
	Kind     string  `json:"kind"` // "airport" or "navaid"
	ID       string  `json:"id"`   // airport ident, or navaid id
	Code     string  `json:"code"`
	IATA     string  `json:"iata,omitempty"`
	Name     string  `json:"name"`
	Type     string  `json:"type"`
	Lat      float64 `json:"lat"`
	Lon      float64 `json:"lon"`
	Location string  `json:"location,omitempty"`
}

func (ix *Index) airportHit(i int32) SearchHit {
	a := &ix.D.Airports[i]
	loc := a.Municipality
	if c := ix.D.Countries[a.Country]; c != "" {
		if loc != "" {
			loc += ", "
		}
		loc += c
	}
	return SearchHit{Kind: "airport", ID: a.Ident, Code: a.Code(), IATA: a.IATA, Name: a.Name,
		Type: TypeNames[a.Type], Lat: a.Lat, Lon: a.Lon, Location: loc}
}

// Search finds airports by code or name and navaids by ident. Exact code
// matches come first, then names starting with the text, then names
// containing it; each group in importance order.
func (ix *Index) Search(q string, limit int) []SearchHit {
	q = strings.ToUpper(strings.TrimSpace(q))
	out := []SearchHit{}
	if q == "" || limit <= 0 {
		return out
	}
	taken := map[int32]bool{}
	for _, i := range ix.airportsByCode[q] {
		if len(out) >= limit {
			return out
		}
		taken[i] = true
		out = append(out, ix.airportHit(i))
	}
	for _, i := range ix.navaidsByIdent[q] {
		if len(out) >= limit {
			return out
		}
		n := &ix.D.Navaids[i]
		out = append(out, SearchHit{Kind: "navaid", ID: strconv.Itoa(n.ID), Code: n.Ident, Name: n.Name,
			Type: n.Type, Lat: n.Lat, Lon: n.Lon, Location: ix.D.Countries[n.Country]})
	}
	if len(q) < 2 {
		return out
	}
	for pass := 0; pass < 2 && len(out) < limit; pass++ {
		for i, text := range ix.airportText {
			n := int32(i)
			if taken[n] {
				continue
			}
			var match bool
			if pass == 0 {
				match = strings.HasPrefix(text, q) || strings.Contains(text, " "+q)
			} else {
				match = strings.Contains(text, q)
			}
			if !match {
				continue
			}
			taken[n] = true
			out = append(out, ix.airportHit(n))
			if len(out) >= limit {
				break
			}
		}
	}
	return out
}

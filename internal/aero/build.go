package aero

import (
	"encoding/csv"
	"fmt"
	"io"
	"math"
	"sort"
	"strconv"
	"strings"
	"time"
)

// Sources holds the OurAirports CSV files Build reads.
type Sources struct {
	Airports    io.Reader // airports.csv
	Runways     io.Reader // runways.csv
	Frequencies io.Reader // airport-frequencies.csv
	Navaids     io.Reader // navaids.csv
	Countries   io.Reader // countries.csv
	Regions     io.Reader // regions.csv
}

// Minimum row counts. Fewer means the download was cut short or the source
// changed shape, and Build refuses rather than ship a half-empty map.
const (
	minAirports    = 50000
	minRunways     = 30000
	minFrequencies = 15000
	minNavaids     = 8000
	minCountries   = 200
	minRegions     = 3000
)

// table is a parsed CSV with columns looked up by header name.
type table struct {
	name string
	cols map[string]int
	rows [][]string
}

func readTable(name string, r io.Reader, min int, required ...string) (*table, error) {
	cr := csv.NewReader(r)
	cr.FieldsPerRecord = -1
	cr.ReuseRecord = false
	recs, err := cr.ReadAll()
	if err != nil {
		return nil, fmt.Errorf("%s: %w", name, err)
	}
	if len(recs) == 0 {
		return nil, fmt.Errorf("%s: empty", name)
	}
	t := &table{name: name, cols: map[string]int{}, rows: recs[1:]}
	for i, h := range recs[0] {
		t.cols[strings.TrimSpace(strings.TrimPrefix(h, "\ufeff"))] = i
	}
	for _, c := range required {
		if _, ok := t.cols[c]; !ok {
			return nil, fmt.Errorf("%s: no %q column: the source has changed shape", name, c)
		}
	}
	if len(t.rows) < min {
		return nil, fmt.Errorf("%s: only %d rows, expected at least %d", name, len(t.rows), min)
	}
	return t, nil
}

// get returns a trimmed field, or "" if the row is short.
func (t *table) get(row []string, col string) string {
	i, ok := t.cols[col]
	if !ok || i >= len(row) {
		return ""
	}
	return strings.TrimSpace(row[i])
}

func (t *table) float(row []string, col string) (float64, bool) {
	s := t.get(row, col)
	if s == "" {
		return 0, false
	}
	v, err := strconv.ParseFloat(s, 64)
	if err != nil || math.IsNaN(v) || math.IsInf(v, 0) {
		return 0, false
	}
	return v, true
}

func (t *table) int32(row []string, col string) (int32, bool) {
	v, ok := t.float(row, col)
	if !ok || v > math.MaxInt32 || v < math.MinInt32 {
		return 0, false
	}
	return int32(math.Round(v)), true
}

func (t *table) latLon(row []string, latCol, lonCol string) (float64, float64, bool) {
	lat, ok1 := t.float(row, latCol)
	lon, ok2 := t.float(row, lonCol)
	if !ok1 || !ok2 || lat < -90 || lat > 90 || lon < -180 || lon > 180 {
		return 0, 0, false
	}
	if lat == 0 && lon == 0 {
		return 0, 0, false // a placeholder, not a field in the Gulf of Guinea
	}
	return lat, lon, true
}

func yes(s string) bool {
	return s == "1" || strings.EqualFold(s, "yes") || strings.EqualFold(s, "true")
}

// Build parses the OurAirports CSVs into a Dataset.
func Build(src Sources, source string) (*Dataset, error) {
	d := &Dataset{
		Version:   FormatVersion,
		Generated: time.Now().UTC(),
		Source:    source,
		Countries: map[string]string{},
		Regions:   map[string]string{},
	}

	ct, err := readTable("countries.csv", src.Countries, minCountries, "code", "name")
	if err != nil {
		return nil, err
	}
	for _, row := range ct.rows {
		if c := ct.get(row, "code"); c != "" {
			d.Countries[c] = ct.get(row, "name")
		}
	}

	rt, err := readTable("regions.csv", src.Regions, minRegions, "code", "name")
	if err != nil {
		return nil, err
	}
	for _, row := range rt.rows {
		if c := rt.get(row, "code"); c != "" {
			d.Regions[c] = rt.get(row, "name")
		}
	}

	at, err := readTable("airports.csv", src.Airports, minAirports,
		"ident", "type", "name", "latitude_deg", "longitude_deg", "elevation_ft", "iso_country",
		"iso_region", "municipality", "scheduled_service", "iata_code", "gps_code", "local_code")
	if err != nil {
		return nil, err
	}
	seen := map[string]bool{}
	for _, row := range at.rows {
		ident := at.get(row, "ident")
		typ, ok := sourceTypes[at.get(row, "type")]
		if ident == "" || !ok || seen[ident] {
			continue
		}
		lat, lon, ok := at.latLon(row, "latitude_deg", "longitude_deg")
		if !ok {
			continue
		}
		seen[ident] = true
		a := Airport{
			Ident:        ident,
			ICAO:         at.get(row, "icao_code"),
			GPS:          at.get(row, "gps_code"),
			IATA:         at.get(row, "iata_code"),
			Local:        at.get(row, "local_code"),
			Type:         typ,
			Name:         at.get(row, "name"),
			Lat:          lat,
			Lon:          lon,
			Continent:    at.get(row, "continent"),
			Country:      at.get(row, "iso_country"),
			Region:       at.get(row, "iso_region"),
			Municipality: at.get(row, "municipality"),
			Scheduled:    yes(at.get(row, "scheduled_service")),
			Home:         at.get(row, "home_link"),
			Wiki:         at.get(row, "wikipedia_link"),
			Keywords:     at.get(row, "keywords"),
		}
		a.Elev, a.HasElev = at.int32(row, "elevation_ft")
		d.Airports = append(d.Airports, a)
	}

	rwt, err := readTable("runways.csv", src.Runways, minRunways,
		"airport_ident", "length_ft", "width_ft", "surface", "lighted", "closed",
		"le_ident", "le_latitude_deg", "le_longitude_deg", "he_ident", "he_latitude_deg", "he_longitude_deg")
	if err != nil {
		return nil, err
	}
	longest := map[string]int32{}
	end := func(row []string, p string) RunwayEnd {
		e := RunwayEnd{Ident: rwt.get(row, p+"_ident")}
		e.Lat, e.Lon, e.HasPos = rwt.latLon(row, p+"_latitude_deg", p+"_longitude_deg")
		e.Elev, e.HasElev = rwt.int32(row, p+"_elevation_ft")
		if h, ok := rwt.float(row, p+"_heading_degT"); ok {
			e.Heading, e.HasHeading = float32(h), true
		}
		e.DisplacedFt, e.HasDisplaced = rwt.int32(row, p+"_displaced_threshold_ft")
		return e
	}
	for _, row := range rwt.rows {
		ap := rwt.get(row, "airport_ident")
		if ap == "" || !seen[ap] || yes(rwt.get(row, "closed")) {
			continue
		}
		r := Runway{
			Airport: ap,
			Surface: rwt.get(row, "surface"),
			Lighted: yes(rwt.get(row, "lighted")),
			LE:      end(row, "le"),
			HE:      end(row, "he"),
		}
		r.LengthFt, _ = rwt.int32(row, "length_ft")
		r.WidthFt, _ = rwt.int32(row, "width_ft")
		// A runway drawn between two thresholds more than ~10 km apart is a
		// data-entry error (swapped sign, wrong degree), not a runway.
		if r.Drawable() && haversineKm(r.LE.Lat, r.LE.Lon, r.HE.Lat, r.HE.Lon) > 10 {
			r.LE.HasPos, r.HE.HasPos = false, false
		}
		if r.LengthFt > longest[ap] {
			longest[ap] = r.LengthFt
		}
		d.Runways = append(d.Runways, r)
	}

	ft, err := readTable("airport-frequencies.csv", src.Frequencies, minFrequencies,
		"airport_ident", "type", "description", "frequency_mhz")
	if err != nil {
		return nil, err
	}
	for _, row := range ft.rows {
		ap := ft.get(row, "airport_ident")
		mhz, ok := ft.float(row, "frequency_mhz")
		if ap == "" || !seen[ap] || !ok || mhz <= 0 {
			continue
		}
		d.Frequencies = append(d.Frequencies, Frequency{
			Airport: ap,
			Type:    strings.ToUpper(ft.get(row, "type")),
			Desc:    ft.get(row, "description"),
			MHz:     mhz,
		})
	}

	nt, err := readTable("navaids.csv", src.Navaids, minNavaids,
		"id", "ident", "name", "type", "frequency_khz", "latitude_deg", "longitude_deg")
	if err != nil {
		return nil, err
	}
	for _, row := range nt.rows {
		id, err := strconv.Atoi(nt.get(row, "id"))
		if err != nil {
			continue
		}
		lat, lon, ok := nt.latLon(row, "latitude_deg", "longitude_deg")
		if !ok {
			continue
		}
		n := Navaid{
			ID:         id,
			Ident:      nt.get(row, "ident"),
			Name:       nt.get(row, "name"),
			Type:       strings.ToUpper(nt.get(row, "type")),
			Lat:        lat,
			Lon:        lon,
			Country:    nt.get(row, "iso_country"),
			DMEChannel: nt.get(row, "dme_channel"),
			Usage:      nt.get(row, "usageType"),
			Power:      nt.get(row, "power"),
			Airport:    nt.get(row, "associated_airport"),
		}
		n.Category = NavCategory(n.Type)
		n.FreqKHz, _ = nt.float(row, "frequency_khz")
		n.DMEFreqKHz, _ = nt.float(row, "dme_frequency_khz")
		n.Elev, n.HasElev = nt.int32(row, "elevation_ft")
		n.DMELat, n.DMELon, n.HasDMEPos = nt.latLon(row, "dme_latitude_deg", "dme_longitude_deg")
		n.SlavedVar, n.HasSlaved = nt.float(row, "slaved_variation_deg")
		n.MagVar, n.HasMagVar = nt.float(row, "magnetic_variation_deg")
		if n.Airport != "" && !seen[n.Airport] {
			n.Airport = ""
		}
		d.Navaids = append(d.Navaids, n)
	}

	// Most important first: a viewport that holds more than the client can draw
	// keeps the airliners' airports and drops the farm strips.
	for i := range d.Airports {
		d.Airports[i].LongestFt = longest[d.Airports[i].Ident]
	}
	sort.SliceStable(d.Airports, func(i, j int) bool {
		return airportScore(&d.Airports[i]) > airportScore(&d.Airports[j])
	})
	sort.SliceStable(d.Runways, func(i, j int) bool { return d.Runways[i].LengthFt > d.Runways[j].LengthFt })
	sort.SliceStable(d.Navaids, func(i, j int) bool { return navaidScore(&d.Navaids[i]) > navaidScore(&d.Navaids[j]) })

	return d, nil
}

var typeRank = [numTypes]int{TypeLarge: 7, TypeMedium: 6, TypeSmall: 5, TypeSeaplane: 4, TypeHeliport: 3, TypeBalloonport: 2, TypeClosed: 1}

func airportScore(a *Airport) int {
	s := typeRank[a.Type] * 1_000_000
	if a.Scheduled {
		s += 400_000
	}
	if a.IATA != "" {
		s += 200_000
	}
	if a.ICAO != "" {
		s += 100_000
	}
	l := int(a.LongestFt)
	if l > 30_000 {
		l = 30_000
	}
	return s + l
}

func navaidScore(n *Navaid) int {
	s := 0
	switch n.Category {
	case NavVOR:
		s = 3000
	case NavDME:
		s = 2000
	case NavNDB:
		s = 1000
	}
	switch n.Power {
	case "HIGH":
		s += 300
	case "MEDIUM":
		s += 200
	case "LOW":
		s += 100
	}
	return s
}

func haversineKm(lat1, lon1, lat2, lon2 float64) float64 {
	const r = 6371.0
	p1, p2 := lat1*math.Pi/180, lat2*math.Pi/180
	dp, dl := p2-p1, (lon2-lon1)*math.Pi/180
	a := math.Sin(dp/2)*math.Sin(dp/2) + math.Cos(p1)*math.Cos(p2)*math.Sin(dl/2)*math.Sin(dl/2)
	return 2 * r * math.Asin(math.Min(1, math.Sqrt(a)))
}

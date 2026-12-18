// Package aero holds the aviation reference data shown on the map: airports,
// runways, airport radio frequencies and radio navigation aids.
//
// The data comes from OurAirports (https://ourairports.com/data/), which is
// dedicated to the public domain. It is downloaded and compacted at build time
// by cmd/aerodata into a single gzip-compressed gob file, so a running
// launcher never fetches it. The launcher loads that file and answers
// viewport queries from an in-memory grid index.
package aero

import (
	"compress/gzip"
	"encoding/gob"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"time"
)

// FormatVersion changes whenever the on-disk layout of Dataset changes.
const FormatVersion = 1

// FileName is the name of the compiled data file inside the data directory.
const FileName = "aero.gob.gz"

// Airport types. The numeric value is what the map client receives.
const (
	TypeLarge uint8 = iota
	TypeMedium
	TypeSmall
	TypeSeaplane
	TypeHeliport
	TypeBalloonport
	TypeClosed
	numTypes
)

// TypeNames are the client-facing names of the airport types, indexed by type.
var TypeNames = [numTypes]string{"large", "medium", "small", "seaplane", "heliport", "balloonport", "closed"}

// TypeLabels are human-readable airport type names, indexed by type.
var TypeLabels = [numTypes]string{"Large airport", "Medium airport", "Small airfield", "Seaplane base", "Heliport", "Balloon port", "Closed"}

var sourceTypes = map[string]uint8{
	"large_airport":  TypeLarge,
	"medium_airport": TypeMedium,
	"small_airport":  TypeSmall,
	"seaplane_base":  TypeSeaplane,
	"heliport":       TypeHeliport,
	"balloonport":    TypeBalloonport,
	"closed":         TypeClosed,
}

// Navaid categories used by the map's layer toggles.
const (
	NavVOR uint8 = iota // VOR, VOR-DME, VORTAC
	NavDME              // DME, TACAN
	NavNDB              // NDB, NDB-DME
	numNavCats
)

// NavCatNames are the client-facing navaid category names.
var NavCatNames = [numNavCats]string{"vor", "dme", "ndb"}

// NavCategory maps an OurAirports navaid type to its map category.
func NavCategory(typ string) uint8 {
	switch typ {
	case "NDB", "NDB-DME":
		return NavNDB
	case "DME", "TACAN":
		return NavDME
	default:
		return NavVOR
	}
}

// Airport is one aerodrome. Airports in a Dataset are sorted most important
// first, so taking a prefix of any filtered list keeps the busiest fields.
type Airport struct {
	Ident        string // OurAirports ident: unique key, used by runways and frequencies
	ICAO         string // ICAO location indicator, if it has one
	GPS          string // GPS code (often the ICAO code, or a national code)
	IATA         string
	Local        string // national/local code (e.g. FAA LID)
	Type         uint8
	Name         string
	Lat, Lon     float64
	Elev         int32
	HasElev      bool
	Continent    string
	Country      string // ISO 3166-1 alpha-2
	Region       string // ISO 3166-2
	Municipality string
	Scheduled    bool // has scheduled airline service
	Home         string
	Wiki         string
	Keywords     string
	LongestFt    int32 // longest open runway, 0 if unknown
}

// Code is the code a pilot or a radio message would use for the airport.
func (a *Airport) Code() string {
	switch {
	case a.ICAO != "":
		return a.ICAO
	case a.GPS != "":
		return a.GPS
	default:
		return a.Ident
	}
}

// RunwayEnd is one threshold of a runway.
type RunwayEnd struct {
	Ident        string // designator, e.g. "09L"
	Lat, Lon     float64
	HasPos       bool
	Elev         int32
	HasElev      bool
	Heading      float32 // true heading, degrees
	HasHeading   bool
	DisplacedFt  int32
	HasDisplaced bool
}

// Runway is one runway (or helipad) of an airport.
type Runway struct {
	Airport  string // Airport.Ident
	LengthFt int32
	WidthFt  int32
	Surface  string
	Lighted  bool
	LE, HE   RunwayEnd
}

// Drawable reports whether both thresholds have coordinates.
func (r *Runway) Drawable() bool { return r.LE.HasPos && r.HE.HasPos }

// Frequency is one published radio frequency of an airport.
type Frequency struct {
	Airport string // Airport.Ident
	Type    string // TWR, GND, ATIS, APP, CTAF, ...
	Desc    string
	MHz     float64
}

// Navaid is a radio navigation aid: VOR, DME, TACAN, NDB and combinations.
type Navaid struct {
	ID         int // OurAirports id: unique key
	Ident      string
	Name       string
	Type       string
	FreqKHz    float64
	Lat, Lon   float64
	Elev       int32
	HasElev    bool
	Country    string
	DMEFreqKHz float64
	DMEChannel string
	DMELat     float64
	DMELon     float64
	HasDMEPos  bool
	SlavedVar  float64
	HasSlaved  bool
	MagVar     float64
	HasMagVar  bool
	Usage      string // HI, LO, BOTH, TERMINAL, RNAV
	Power      string // HIGH, MEDIUM, LOW
	Airport    string // associated Airport.Ident
	Category   uint8
}

// Dataset is everything cmd/aerodata produces.
type Dataset struct {
	Version     int
	Generated   time.Time
	Source      string
	Airports    []Airport
	Runways     []Runway
	Frequencies []Frequency
	Navaids     []Navaid
	Countries   map[string]string // ISO code -> name
	Regions     map[string]string // ISO 3166-2 code -> name
}

// Save writes the dataset to dir/FileName atomically.
func (d *Dataset) Save(dir string) (string, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return "", err
	}
	path := filepath.Join(dir, FileName)
	tmp, err := os.CreateTemp(dir, FileName+".tmp*")
	if err != nil {
		return "", err
	}
	defer os.Remove(tmp.Name()) //nolint:errcheck // gone after a successful rename
	zw, err := gzip.NewWriterLevel(tmp, gzip.BestCompression)
	if err != nil {
		tmp.Close() //nolint:errcheck,gosec
		return "", err
	}
	if err := gob.NewEncoder(zw).Encode(d); err != nil {
		tmp.Close() //nolint:errcheck,gosec
		return "", err
	}
	if err := zw.Close(); err != nil {
		tmp.Close() //nolint:errcheck,gosec
		return "", err
	}
	if err := tmp.Chmod(0o644); err != nil {
		tmp.Close() //nolint:errcheck,gosec
		return "", err
	}
	if err := tmp.Close(); err != nil {
		return "", err
	}
	return path, os.Rename(tmp.Name(), path)
}

// LoadFile reads a dataset written by Save.
func LoadFile(path string) (*Dataset, error) {
	f, err := os.Open(path) //nolint:gosec // path comes from the launcher's own config
	if err != nil {
		return nil, err
	}
	defer f.Close() //nolint:errcheck
	return Read(f)
}

// Read decodes a dataset written by Save.
func Read(r io.Reader) (*Dataset, error) {
	zr, err := gzip.NewReader(r)
	if err != nil {
		return nil, err
	}
	defer zr.Close() //nolint:errcheck
	var d Dataset
	if err := gob.NewDecoder(zr).Decode(&d); err != nil {
		return nil, err
	}
	if d.Version != FormatVersion {
		return nil, fmt.Errorf("aviation data format %d, this build reads %d: rebuild the data", d.Version, FormatVersion)
	}
	return &d, nil
}

package main

import (
	"encoding/json"
	"math"
	"net/http"
	"net/http/httptest"
	"sync"
	"testing"
	"time"
)

func volts(v float64) *float64 { return &v }

// The broker's battery/solar volts reach the dashboard unchanged; a board
// without dividers has neither key.
func TestDevicesCarryPower(t *testing.T) {
	_, mux, fb := newTestServerWithBroker(t)
	fb.nodes = []brokerNode{
		{MAC: "aa:bb:cc:dd:ee:09", Online: true, Stats: &nodeStats{At: "2026-12-18T12:00:00Z", HeapFree: 1, CPUPct: 1, BatteryV: volts(3.968), SolarV: volts(5.512)}},
		{MAC: "aa:bb:cc:dd:ee:08", Online: true, Stats: &nodeStats{At: "2026-12-18T12:00:00Z", HeapFree: 1, CPUPct: 1}},
	}
	_, list := doJSONList(t, mux, "GET", "/api/devices", "admintok")
	byMac := map[string]map[string]any{}
	for _, d := range list {
		byMac[d["mac"].(string)] = d
	}
	st, _ := byMac["aa:bb:cc:dd:ee:09"]["stats"].(map[string]any)
	if st == nil || st["battery_v"] != 3.968 || st["solar_v"] != 5.512 {
		t.Fatalf("power: %v", byMac["aa:bb:cc:dd:ee:09"]["stats"])
	}
	plain, _ := byMac["aa:bb:cc:dd:ee:08"]["stats"].(map[string]any)
	if _, ok := plain["battery_v"]; ok || plain["solar_v"] != nil {
		t.Fatalf("no dividers must mean no power keys: %v", plain)
	}
}

// Only an online board's fresh, plausible sample counts.
func TestFreshPower(t *testing.T) {
	now := time.Date(2026, 12, 18, 12, 0, 0, 0, time.UTC)
	n := brokerNode{MAC: "aa", Online: true, Stats: &nodeStats{At: now.Add(-30 * time.Second).Format(time.RFC3339), BatteryV: volts(3.9), SolarV: volts(5.4)}}
	if bat, sol := freshPower(n, now); bat == nil || *bat != 3.9 || sol == nil || *sol != 5.4 {
		t.Fatalf("fresh sample: %v %v", bat, sol)
	}
	// The sampler's clock is read before the broker fetch, so a frame that
	// arrives in between carries a stamp just after "now"; it is fresh.
	ahead := n
	ahead.Stats = &nodeStats{At: now.Add(2 * time.Second).Format(time.RFC3339), BatteryV: volts(3.9)}
	if bat, _ := freshPower(ahead, now); bat == nil {
		t.Fatal("a sample stamped just after the sampler clock was dropped")
	}
	stale := n
	stale.Stats = &nodeStats{At: now.Add(-121 * time.Second).Format(time.RFC3339), BatteryV: volts(3.9)}
	offline := n
	offline.Online = false
	bogus := n
	bogus.Stats = &nodeStats{At: n.Stats.At, BatteryV: volts(math.NaN()), SolarV: volts(99)}
	for name, c := range map[string]brokerNode{"stale": stale, "offline": offline, "bogus": bogus, "no stats": {MAC: "aa", Online: true}} {
		if bat, sol := freshPower(c, now); bat != nil || sol != nil {
			t.Fatalf("%s counted: %v %v", name, bat, sol)
		}
	}
}

// The sampler averages each board's volts per 5-minute bucket into
// metrics_power, rolls them up hourly, and the metrics API serves them with
// gaps (null) where a board reported nothing, e.g. solar at night.
func TestPowerHistory(t *testing.T) {
	s, _ := newTestServer(t)
	now := time.Date(2026, 12, 18, 10, 0, 0, 0, time.UTC)
	var mu sync.Mutex
	nodes := []brokerNode{
		{MAC: "aa", Online: true, Stats: &nodeStats{At: now.Format(time.RFC3339), BatteryV: volts(3.9), SolarV: volts(5.0)}},
		{MAC: "bb", Online: true, Stats: &nodeStats{At: now.Format(time.RFC3339)}},
	}
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		defer mu.Unlock()
		if r.URL.Path == "/status" {
			json.NewEncoder(w).Encode(brokerSnapshot{Uptime: 100, NodesOnline: 2, NodesTotal: 2})
		} else {
			json.NewEncoder(w).Encode(nodes)
		}
	}))
	defer srv.Close()
	t.Setenv("BROKER_STATUS_URL", srv.URL)
	s.sampleTelemetry(now)
	mu.Lock()
	nodes[0].Stats = &nodeStats{At: now.Add(time.Minute).Format(time.RFC3339), BatteryV: volts(3.7), SolarV: volts(6.0)}
	mu.Unlock()
	s.sampleTelemetry(now.Add(time.Minute))
	// next bucket: night, battery only
	mu.Lock()
	nodes[0].Stats = &nodeStats{At: now.Add(5 * time.Minute).Format(time.RFC3339), BatteryV: volts(3.6)}
	mu.Unlock()
	s.sampleTelemetry(now.Add(5 * time.Minute))
	s.sampleTelemetry(now.Add(10 * time.Minute)) // flushes the 10:05 bucket too

	var bat float64
	var sol *float64
	if err := s.store.DB().QueryRow(`SELECT battery_v,solar_v FROM metrics_power WHERE step='5m' AND mac='aa' AND ts=?`, now.Unix()).Scan(&bat, &sol); err != nil {
		t.Fatal(err)
	}
	if math.Abs(bat-3.8) > 1e-9 || sol == nil || math.Abs(*sol-5.5) > 1e-9 {
		t.Fatalf("5m averages: bat=%v sol=%v", bat, sol)
	}
	if err := s.store.DB().QueryRow(`SELECT solar_v FROM metrics_power WHERE step='5m' AND mac='aa' AND ts=?`, now.Add(5*time.Minute).Unix()).Scan(&sol); err != nil || sol != nil {
		t.Fatalf("night bucket must store solar as NULL: %v %v", sol, err)
	}
	var rows int
	s.store.DB().QueryRow(`SELECT COUNT(*) FROM metrics_power WHERE mac='bb'`).Scan(&rows)
	if rows != 0 {
		t.Fatal("a board without dividers must not get power rows")
	}

	rr := httptest.NewRecorder()
	s.handleMetricsAt(rr, httptest.NewRequest("GET", "/api/metrics?entity=power&id=AA&range=24h", nil), now.Add(10*time.Minute))
	var out struct {
		From   int64                 `json:"from"`
		Step   int64                 `json:"step_sec"`
		Series map[string][]*float64 `json:"series"`
	}
	if rr.Code != 200 || json.Unmarshal(rr.Body.Bytes(), &out) != nil {
		t.Fatalf("%d %s", rr.Code, rr.Body.String())
	}
	at := func(key string, ts time.Time) *float64 { return out.Series[key][(ts.Unix()-out.From)/out.Step] }
	if v := at("battery_v", now); v == nil || math.Abs(*v-3.8) > 1e-9 {
		t.Fatalf("battery series: %v", v)
	}
	if v := at("solar_v", now.Add(5*time.Minute)); v != nil {
		t.Fatalf("night solar must be a gap, got %v", *v)
	}
	if v := at("battery_v", now.Add(5*time.Minute)); v == nil || *v != 3.6 {
		t.Fatalf("night battery: %v", v)
	}

	// hourly rollup keeps NULL-only columns NULL and averages the rest
	if err := s.maintainMetrics(now.Add(2 * time.Hour)); err != nil {
		t.Fatal(err)
	}
	if err := s.store.DB().QueryRow(`SELECT battery_v,solar_v FROM metrics_power WHERE step='1h' AND mac='aa' AND ts=?`, now.Unix()).Scan(&bat, &sol); err != nil {
		t.Fatal(err)
	}
	if math.Abs(bat-3.7) > 1e-9 || sol == nil || math.Abs(*sol-5.5) > 1e-9 {
		t.Fatalf("1h rollup: bat=%v sol=%v", bat, sol)
	}
}

// Below 3.5 V a board raises node.battery_low (critical below 3.3 V); it
// clears only above 3.6 V, and a board that went offline keeps it.
func TestBatteryLowAlert(t *testing.T) {
	s := activityTestServer(t)
	now := time.Date(2026, 12, 18, 2, 0, 0, 0, time.UTC)
	key := "node.battery_low:aa:bb"
	step := 0
	// observeAt samples once; stats is nil (no STATS) or built from the sampler clock.
	observeAt := func(online bool, stats func(at time.Time) *nodeStats) (activeAlert, bool) {
		step++
		at := now.Add(time.Duration(step) * time.Minute)
		n := brokerNode{MAC: "aa:bb", Online: online, RemoteIP: "1.2.3.4"}
		if stats != nil {
			n.Stats = stats(at)
		}
		s.observeActivity([]brokerNode{n}, true, at)
		s.activity.mu.RLock()
		defer s.activity.mu.RUnlock()
		a, ok := s.activity.alerts[key]
		return a, ok
	}
	observe := func(online bool, v *float64) (activeAlert, bool) {
		if v == nil {
			return observeAt(online, nil)
		}
		return observeAt(online, func(at time.Time) *nodeStats { return &nodeStats{At: at.Format(time.RFC3339), BatteryV: v} })
	}
	if _, ok := observe(true, volts(3.8)); ok {
		t.Fatal("healthy battery raised an alert")
	}
	a, ok := observe(true, volts(3.45))
	if !ok || a.Severity != "warn" || a.Message != "Board-AABB battery 3.45 V" || a.Data["battery_v"] != 3.45 {
		t.Fatalf("low battery: %+v %v", a, ok)
	}
	if a, _ = observe(true, volts(3.25)); a.Severity != "critical" {
		t.Fatalf("critical: %+v", a)
	}
	if _, ok = observe(true, volts(3.55)); !ok {
		t.Fatal("cleared inside the hysteresis band")
	}
	if _, ok = observe(false, nil); !ok {
		t.Fatal("an offline board lost its low-battery warning")
	}
	// Online but no recent STATS (stale, or not sent yet) is unknown, not a recharge.
	if _, ok = observe(true, nil); !ok {
		t.Fatal("a board without STATS lost its low-battery warning")
	}
	if _, ok = observeAt(true, func(at time.Time) *nodeStats {
		return &nodeStats{At: at.Add(-10 * time.Minute).Format(time.RFC3339), BatteryV: volts(3.9)}
	}); !ok {
		t.Fatal("a stale sample cleared the low-battery warning")
	}
	// A frame stamped just after the sampler clock still counts as a reading.
	if _, ok = observeAt(true, func(at time.Time) *nodeStats {
		return &nodeStats{At: at.Add(2 * time.Second).Format(time.RFC3339), BatteryV: volts(3.45)}
	}); !ok {
		t.Fatal("a sample stamped after the sampler clock cleared the warning")
	}
	if _, ok = observe(true, volts(3.65)); ok {
		t.Fatal("recharged battery still alerting")
	}
	if _, ok = observe(true, volts(3.40)); !ok {
		t.Fatal("a second low battery did not alert")
	}
	// A fresh report without a battery reading: the sense wire was removed.
	if _, ok = observeAt(true, func(at time.Time) *nodeStats { return &nodeStats{At: at.Format(time.RFC3339)} }); ok {
		t.Fatal("alert kept after the board stopped reporting a battery")
	}
	var raised, cleared int
	s.store.DB().QueryRow(`SELECT COUNT(*) FROM events WHERE kind='alert.raised' AND subject_id=?`, key).Scan(&raised)
	s.store.DB().QueryRow(`SELECT COUNT(*) FROM events WHERE kind='alert.cleared' AND subject_id=?`, key).Scan(&cleared)
	if raised != 2 || cleared != 2 {
		t.Fatalf("two raises and two clears expected, got %d/%d", raised, cleared)
	}
	if _, ok := operationalAlertTitles["node.battery_low"]; !ok {
		t.Fatal("ops email has no title for the battery alert")
	}
}

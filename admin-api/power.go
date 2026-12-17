package main

import (
	"math"
	"time"
)

// Battery and solar telemetry: an S3 with resistor dividers on its ADC pins
// (firmware 2.4.26+) reports the 18650 cell and the solar panel voltage in
// every STATS sample. A board without them reports neither, and a dark panel
// leaves solar out.
const (
	// An 18650 at rest holds ~3.7 V at 20 % and ~3.5 V at 5 %; the cell's
	// protection cuts off near 2.5-3.0 V. The alert is raised below
	// batteryLowV and turns critical below batteryCriticalV.
	batteryLowV      = 3.50
	batteryCriticalV = 3.30
	// An active alert clears only above this, so the dip under radio load does not flap it.
	batteryClearV = 3.60
	// The firmware's divider ratio is at most 20 on a ~3.1 V pin.
	maxPowerV = 62.0
)

// freshPower returns an online board's battery and solar volts from a STATS
// sample at most two minutes old (as health scoring does), nil otherwise.
func freshPower(n brokerNode, now time.Time) (bat, sol *float64) {
	st := n.Stats
	if !n.Online || st == nil {
		return nil, nil
	}
	at, err := time.Parse(time.RFC3339, st.At)
	if err != nil {
		return nil, nil
	}
	if age := now.Sub(at); age < 0 || age > 120*time.Second {
		return nil, nil
	}
	valid := func(v *float64) *float64 {
		if v == nil || math.IsNaN(*v) || *v <= 0 || *v > maxPowerV {
			return nil
		}
		return v
	}
	return valid(st.BatteryV), valid(st.SolarV)
}

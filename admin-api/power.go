package main

import (
	"math"
	"time"
)

// Battery and solar telemetry: a board with resistor dividers on its ADC pins
// (firmware 2.4.26+; S3 GPIO 15/16, C3 GPIO 3/4) reports the 18650 cell and the solar panel voltage in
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
	// The sampler reads its clock before it asks the broker for nodes, so a
	// STATS frame that lands in between is stamped slightly after "now".
	statsClockSlack = 5 * time.Minute
)

// freshStats reports whether an online board's last STATS sample is at most
// two minutes old (as health scoring does).
func freshStats(n brokerNode, now time.Time) bool {
	if !n.Online || n.Stats == nil {
		return false
	}
	at, err := time.Parse(time.RFC3339, n.Stats.At)
	if err != nil {
		return false
	}
	age := now.Sub(at)
	return age >= -statsClockSlack && age <= 120*time.Second
}

// freshPower returns an online board's battery and solar volts from a fresh
// STATS sample (see freshStats), nil otherwise.
func freshPower(n brokerNode, now time.Time) (bat, sol *float64) {
	if !freshStats(n, now) {
		return nil, nil
	}
	valid := func(v *float64) *float64 {
		if v == nil || math.IsNaN(*v) || *v <= 0 || *v > maxPowerV {
			return nil
		}
		return v
	}
	return valid(n.Stats.BatteryV), valid(n.Stats.SolarV)
}

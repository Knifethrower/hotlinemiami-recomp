//! Heat guard for the on-device build. Some handhelds (RGB30 under ROCKNIX) power off at once when a zone reaches its
//! critical trip under a long full load, and a power-off mid-build also damages a FAT games card. The build only
//! reads /sys/class/thermal (no settings are changed):
//!   below critical - 15 C      all jobs
//!   from critical - 15 C       one job at a time (no new ones while more are running)
//!   from critical - 7 C        every job paused (SIGSTOP on its process group) until below critical - 10 C
//! Only zones with a critical trip count (the kernel powers off on those; a zone without one, e.g. the R36S's
//! gpu-thermal or the Brick's battery, never does). HMLIFT_THERMAL_DIR replaces /sys/class/thermal (tests).

use std::path::PathBuf;

extern "C" {
    fn kill(pid: i32, sig: i32) -> i32;
    fn sync();
}
const SIGCONT: i32 = 18;
const SIGSTOP: i32 = 19;

/// Flush every file system (after the lift, before the output counts as done).
pub fn sync_all_fs() { unsafe { sync() } }

struct Zone { temp: PathBuf, crit: i32 }

pub struct Heat { zones: Vec<Zone>, paused: bool }

#[derive(PartialEq, Clone, Copy)]
pub enum Level { Cool, Warm, Hot }

impl Heat {
    pub fn new() -> Heat {
        let root = PathBuf::from(std::env::var("HMLIFT_THERMAL_DIR").unwrap_or_else(|_| "/sys/class/thermal".into()));
        let mut zones = Vec::new();
        if let Ok(rd) = std::fs::read_dir(&root) {
            for e in rd.flatten() {
                let d = e.path();
                if !d.file_name().map(|n| n.to_string_lossy().starts_with("thermal_zone")).unwrap_or(false) { continue; }
                let temp = d.join("temp");
                if read_i32(&temp).is_none() { continue; }
                let mut crit = None;
                for i in 0..16 {
                    let ty = std::fs::read_to_string(d.join(format!("trip_point_{}_type", i)));
                    let Ok(ty) = ty else { break };
                    if ty.trim() == "critical" {
                        if let Some(t) = read_i32(&d.join(format!("trip_point_{}_temp", i))) {
                            if t > 40000 { crit = Some(crit.map_or(t, |c: i32| c.min(t))); }
                        }
                    }
                }
                if let Some(crit) = crit { zones.push(Zone { temp, crit }); }
            }
        }
        Heat { zones, paused: false }
    }

    /// The hottest zone's distance below its critical trip, in milli-degrees, and its temperature.
    fn margin(&self) -> Option<(i32, i32)> {
        self.zones.iter().filter_map(|z| read_i32(&z.temp).map(|t| (z.crit - t, t))).min_by_key(|m| m.0)
    }

    pub fn level(&mut self) -> Level {
        let Some((m, _)) = self.margin() else { return Level::Cool };
        if m <= 7000 || (self.paused && m < 10000) { Level::Hot }
        else if m <= 15000 { Level::Warm }
        else { Level::Cool }
    }

    /// Pause or resume the given process groups for the current level; reports changes on the progress stream.
    pub fn apply(&mut self, pgids: &[i32], say: &dyn Fn(&str)) -> Level {
        let lv = self.level();
        let t = self.margin().map(|m| m.1 / 1000).unwrap_or(0);
        if lv == Level::Hot && !self.paused {
            for &p in pgids { unsafe { kill(-p, SIGSTOP); } }
            self.paused = true;
            say(&format!("cooling down: {} C", t));
        } else if lv != Level::Hot && self.paused {
            for &p in pgids { unsafe { kill(-p, SIGCONT); } }
            self.paused = false;
            say(&format!("cooled down: {} C", t));
        }
        lv
    }

    pub fn describe(&self) -> String {
        match self.zones.iter().map(|z| z.crit).min() {
            Some(c) => format!("{} thermal zones, critical {} C", self.zones.len(), c / 1000),
            None => "no thermal zones with a critical trip".into(),
        }
    }
}

fn read_i32(p: &std::path::Path) -> Option<i32> {
    std::fs::read_to_string(p).ok()?.trim().parse().ok()
}

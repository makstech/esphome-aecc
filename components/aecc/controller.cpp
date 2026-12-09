#include "controller.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>

namespace esphome {
namespace aecc {

static const char *const TAG = "aecc.control";

float Controller::filter_(float sample) {
  const uint32_t now = millis();
  this->samples_[this->sample_head_] = sample;
  this->stamps_[this->sample_head_] = now;
  this->sample_head_ = (this->sample_head_ + 1) % MAX_SAMPLES;
  if (this->sample_count_ < MAX_SAMPLES)
    this->sample_count_++;
  const float house = sample + this->battery_at_reading_();
  this->rise_house_[this->rise_head_] = house;
  this->rise_stamps_[this->rise_head_] = now;
  this->rise_head_ = (this->rise_head_ + 1) % MAX_RISE_SAMPLES;
  if (this->rise_count_ < MAX_RISE_SAMPLES)
    this->rise_count_++;

  const uint32_t rise = this->effective_rise_delay();
  this->house_floor_ = house;
  float before = INFINITY, after = house;
  for (size_t i = 0; i < this->rise_count_; i++) {
    const uint32_t age = now - this->rise_stamps_[i];
    if (age <= rise)
      this->house_floor_ = std::min(this->house_floor_, this->rise_house_[i]);
    if (age <= SWITCH_AFTER_MS)
      after = std::max(after, this->rise_house_[i]);
    else if (age <= SWITCH_BEFORE_MS)
      before = std::min(before, this->rise_house_[i]);
  }
  if (before < INFINITY && before - after >= SWITCH_OFF_W) {
    this->switched_off_at_ = now;
    // Export as it went: the battery was covering it.
    if (now - this->exported_at_ <= SWITCH_BEFORE_MS)
      this->back_off_();
  }
  if (this->rise_backoff_ms_ > this->rise_ms_ && now - this->switched_off_at_ >= SWITCHING_QUIET_MS &&
      now - this->halved_at_ >= SWITCHING_QUIET_MS) {
    this->rise_backoff_ms_ /= 2;
    this->halved_at_ = now;
    ESP_LOGD(TAG, "no load switching off: rise delay %u ms", (unsigned) this->effective_rise_delay());
  }

  float within[MAX_SAMPLES];
  size_t n = 0;
  for (size_t i = 0; i < this->sample_count_; i++) {
    if (now - this->stamps_[i] <= this->window_ms_)
      within[n++] = this->samples_[i];
  }
  if (n == 0)
    return sample;
  std::sort(within, within + n);
  return within[n / 2];
}

int32_t Controller::taper_limit_(uint16_t soc) const {
  if (this->taper_.empty() || soc < this->taper_.front().soc)
    return INT32_MAX;
  for (size_t i = 1; i < this->taper_.size(); i++) {
    const TaperPoint &a = this->taper_[i - 1], &b = this->taper_[i];
    if (soc < b.soc)
      return a.watts + (b.watts - a.watts) * (int32_t) (soc - a.soc) / (int32_t) (b.soc - a.soc);
  }
  return this->taper_.back().watts;
}

void Controller::limits_(uint16_t soc, bool soc_valid, int32_t *lo, int32_t *hi) const {
  *lo = -this->max_charge_;
  *hi = this->max_discharge_;
  if (!soc_valid)
    return;
  *lo = -std::min(this->max_charge_, this->taper_limit_(soc));
  if (soc <= this->min_soc_)
    *hi = 0;  // empty: may still charge, must not discharge
  if (soc >= this->max_soc_)
    *lo = 0;  // full: may still discharge, must not charge
}

int16_t Controller::clamp_(float target, uint16_t soc, bool soc_valid) const {
  int32_t lo, hi;
  this->limits_(soc, soc_valid, &lo, &hi);
  return (int16_t) std::max((float) lo, std::min((float) hi, target));
}

int16_t Controller::step_(float grid_w, uint16_t soc, bool soc_valid) {
  const float error = grid_w - (float) this->grid_target_;
  const float delta = error * (error < 0 ? this->ease_per_tick_ : this->ramp_per_tick_);
  return this->clamp_((float) this->command_ + delta, soc, soc_valid);
}

int16_t Controller::predict_step_(float grid_w, uint16_t soc, bool soc_valid) {
  const float error = grid_w - (float) this->grid_target_;
  // Toward export the whole error at once; toward import a share, as a margin for a model
  // that is only approximately the inverter.
  return this->clamp_(this->battery_at_reading_() + error * (error < 0 ? 1.0f : this->gain_), soc, soc_valid);
}

void Controller::advance_model_() {
  const float now = this->modelled_[this->modelled_head_];
  this->modelled_head_ = (this->modelled_head_ + 1) % MAX_DELAY_TICKS;
  this->modelled_[this->modelled_head_] = now + ((float) this->command_ - now) * this->alpha_;
}

void Controller::tick(ModbusRtu *inverter, uint16_t soc, bool soc_valid, bool may_command) {
  this->loops_++;

  // Loaded once: the main loop can change it between two reads, and a mode that reads
  // OFF then MANUAL would fall through to the zero-export branch.
  const ControlMode mode = this->parked_ || !may_command ? ControlMode::OFF : this->mode_;
  if (mode != this->last_mode_) {
    this->last_mode_ = mode;
    this->reset_filter_();
    std::fill(this->modelled_, this->modelled_ + MAX_DELAY_TICKS, 0.0f);
    std::fill(this->pv_hist_, this->pv_hist_ + MAX_DELAY_TICKS, NAN);
    std::fill(this->over_hist_, this->over_hist_ + MAX_DELAY_TICKS, INT16_MAX);
    // Whatever the register holds from before is not a push.
    this->guard_agreed_ = false;
  }

  // Read in every mode, so the meter stays a grid reading while nothing is regulated.
  float watts;
  const bool fresh = this->read_meter_(&watts);
  this->meter_fresh_ = fresh;
  // The inverter bus stays idle across an OTA.
  if (this->parked_)
    this->battery_fresh_ = false;
  else
    this->read_telemetry_(inverter);

  if (mode == ControlMode::OFF) {
    this->idle_();
    return;
  }
  // Read before writing: a push this tick's write covered up unseen would pass for load.
  if (this->battery_fresh_)
    this->note_readback_(this->setpoint_read_);

  if (mode == ControlMode::MANUAL) {
    const int32_t asked = this->manual_w_;
    int32_t lo, hi;
    this->limits_(soc, soc_valid, &lo, &hi);
    int32_t target = asked;
    if (target < lo)
      target = lo;
    if (target > hi)
      target = hi;
    if (target != asked && !this->clamped_)
      ESP_LOGW(TAG, "manual setpoint %d W held at %d W by the limits", (int) asked, (int) target);
    this->clamped_ = target != asked;
    this->command_ = (int16_t) target;
    this->deliver_(inverter);
    return;
  }

  if (fresh && this->masked_()) {
    // Hold the command, since the reading may be the push's blip; but pushes come in bursts,
    // and export beyond what they could add would otherwise go uncorrected for seconds.
    // Right after a load switches off they carry the energy manager's target from before it,
    // and keep coming until it catches up, so then they excuse none of it.
    const int32_t explains =
        millis() - this->switched_off_at_ <= STALE_PUSHES_MS ? 0 : this->push_explains_();
    const float floor = (float) (this->grid_target_ - explains - PUSH_EXPORT_MARGIN_W);
    if (this->last_grid_ < floor && this->warm() && !this->frozen_) {
      this->note_export_(this->last_grid_ + (float) explains);
      const int16_t next = this->law_ == ControlLaw::PREDICTIVE
                               ? this->predict_step_(this->last_grid_ - this->pv_rise_(), soc, soc_valid)
                               : this->step_(this->last_grid_, soc, soc_valid);
      this->command_ = this->clamp_(std::min(this->command_, next), soc, soc_valid);
    }
  } else if (fresh) {
    this->anchor_if_lost_();
    const float target = (float) this->grid_target_;
    float grid = this->filtered_;
    if (this->last_grid_ < target - RAW_EXPORT_W) {
      grid = std::min(grid, this->last_grid_);
      this->note_export_(this->last_grid_);
    }
    auto law = [&](float grid_w) {
      return this->law_ == ControlLaw::PREDICTIVE ? this->predict_step_(grid_w - this->pv_rise_(), soc, soc_valid)
                                                  : this->step_(grid_w, soc, soc_valid);
    };
    if (this->frozen_ || !this->warm()) {
      this->command_ = 0;
    } else {
      int16_t next = law(grid);
      // Above the target the battery takes on only what the house drew throughout the rise
      // delay, so when a shorter rise ends the meter falls back no lower than the margin.
      if (grid > target) {
        const float margin = std::min(target, (float) RISE_MARGIN_W);
        next = std::min(next, std::max(law(target), (int16_t) (this->house_floor_ - margin)));
      } else {
        // Export never raises the command: just after a cut the model can still credit the
        // battery with power it has already shed, and take the export for house draw. The
        // limits still apply, or a lowered charge cap or ceiling would hold the old command.
        next = this->clamp_(std::min(next, this->command_), soc, soc_valid);
      }
      this->command_ = next;
    }
    if (this->command_ < -CHARGE_DEADBAND_W && this->command_ > -MIN_CHARGE_W)
      this->command_ = this->clamp_(-MIN_CHARGE_W, soc, soc_valid);
  } else {
    const uint32_t age = this->meter_ == nullptr ? UINT32_MAX : this->meter_->age_ms();
    if (age < this->stale_after_ms_)
      return;  // a dropped frame is not a reason to change the command
    if (this->command_ != 0)
      ESP_LOGW(TAG, "meter stale for %u ms, commanding 0", (unsigned) age);
    this->command_ = 0;
  }

  this->deliver_(inverter);
}

void Controller::note_export_(float reading) {
  if (this->command_ <= 0)
    return;
  const uint32_t now = millis();
  this->exported_at_ = now;
  // Judged here too: a push right after the drop masks the readings filter_() would see it in,
  // and by the next unmasked one the drop has aged into the window it compares against.
  float before = INFINITY;
  for (size_t i = 0; i < this->rise_count_; i++) {
    const uint32_t age = now - this->rise_stamps_[i];
    if (age > SWITCH_AFTER_MS && age <= SWITCH_BEFORE_MS)
      before = std::min(before, this->rise_house_[i]);
  }
  if (before < INFINITY && before - (reading + this->battery_at_reading_()) >= SWITCH_OFF_W) {
    this->switched_off_at_ = now;
    this->back_off_();
  }
}

void Controller::back_off_() {
  const uint32_t now = millis();
  if (now - this->backed_off_at_ < BACK_OFF_EVERY_MS)
    return;
  this->backed_off_at_ = now;
  const uint32_t was = this->effective_rise_delay();
  this->rise_backoff_ms_ = std::min(this->rise_limit_ms_, 2 * was);
  if (this->effective_rise_delay() != was)
    ESP_LOGD(TAG, "export from a load switching off: rise delay %u ms", (unsigned) this->effective_rise_delay());
}

void Controller::reset_filter_() {
  // filter_() scans samples_[0, sample_count_), so the head has to go back too.
  this->sample_count_ = 0;
  this->sample_head_ = 0;
  this->rise_count_ = 0;
  this->rise_head_ = 0;
  // The staleness clock would otherwise count the whole gap.
  this->frozen_since_ = millis();
  this->frozen_ = false;
}

bool Controller::read_meter_(float *watts) {
  if (this->meter_ == nullptr || !this->meter_->poll(watts)) {
    this->meter_ok_ = false;
    return false;
  }
  const uint32_t now = millis();
  if (*watts != this->frozen_value_) {
    this->frozen_value_ = *watts;
    this->frozen_since_ = now;
    this->frozen_ = false;
  } else if (now - this->frozen_since_ > FROZEN_AFTER_MS && !this->frozen_) {
    this->frozen_ = true;
    ESP_LOGW(TAG, "meter has returned exactly %.1f W for %u s; treating it as dead",
             *watts, (unsigned) ((now - this->frozen_since_) / 1000));
  }
  this->last_grid_ = *watts;
  this->meter_ok_ = !this->frozen_;
  if (!this->masked_())
    this->filtered_ = this->filter_(*watts);
  return true;
}

void Controller::idle_() {
  // Go quiet rather than command zero. The inverter falls back to its resting slot a few
  // seconds after the writes stop; a continuous zero is a literal 0 W command and the
  // slot never takes over.
  this->command_ = 0;
  // Nothing is being regulated, so the loop cannot claim health; leaving it at its last
  // value reads as a working loop.
  this->effective_ = false;
}

void Controller::anchor_if_lost_() {
  if (!this->battery_fresh_ || this->masked_())
    return;
  // Measured a tick after the last write, so compare with the model after it.
  const float expected = this->modelled_[this->modelled_head_];
  const float tolerance = FOLLOW_TOLERANCE_W + 0.1f * fabsf(expected);
  if (fabsf((float) this->battery_w_ - expected) <= tolerance) {
    this->lost_ticks_ = 0;
    return;
  }
  if (++this->lost_ticks_ < LOST_TICKS)
    return;
  ESP_LOGD(TAG, "battery at %d W, model at %.0f W: re-anchoring", this->battery_w_, expected);
  std::fill(this->modelled_, this->modelled_ + MAX_DELAY_TICKS, (float) this->battery_w_);
  this->command_ = this->battery_w_;
  this->lost_ticks_ = 0;
}

void Controller::note_readback_(int16_t read) {
  const bool agrees = read == this->written_;
  if (!agrees && this->guard_agreed_) {
    const int32_t excess = std::max<int32_t>(0, (int32_t) read - this->written_);
    this->push_excess_ = this->masked_() ? std::max(this->push_excess_, excess) : excess;
    this->pushed_ = true;
    this->pushed_at_ = millis();
    this->pushes_++;
  }
  this->guard_agreed_ = agrees;
}

bool Controller::guard(ModbusRtu *inverter) {
  if (this->parked_ || this->last_mode_ == ControlMode::OFF ||
      millis() - this->guarded_at_ < GUARD_EVERY_MS)
    return false;
  this->guarded_at_ = millis();
  uint16_t raw;
  if (!inverter->read_one(reg::SETPOINT, &raw, 1))
    return true;
  this->note_readback_((int16_t) raw);
  if ((int16_t) raw != this->command_ && inverter->write_one(reg::SETPOINT, (uint16_t) this->command_, 1))
    this->written_ = this->command_;
  return true;
}

void Controller::read_telemetry_(ModbusRtu *inverter) {
  uint16_t regs[reg::PV_POWER - reg::BATTERY_POWER + 1];
  this->battery_fresh_ = inverter->read(reg::BATTERY_POWER, sizeof(regs) / sizeof(regs[0]), regs, 1);
  if (this->battery_fresh_) {
    this->battery_w_ = (int16_t) regs[0];
    this->grid_port_w_ = (int16_t) regs[reg::GRID_POWER - reg::BATTERY_POWER];
    this->backup_w_ = (int16_t) regs[reg::BACKUP_LOAD - reg::BATTERY_POWER];
    this->setpoint_read_ = (int16_t) regs[reg::SETPOINT - reg::BATTERY_POWER];
    const int32_t pv = -(int32_t) (int16_t) regs[reg::PV_POWER - reg::BATTERY_POWER];
    this->pv_w_ = (int16_t) std::min<int32_t>(pv, INT16_MAX);
  }
  this->telemetry_head_ = (this->telemetry_head_ + 1) % MAX_DELAY_TICKS;
  this->pv_hist_[this->telemetry_head_] = this->battery_fresh_ ? (float) this->pv_w_ : NAN;
  this->over_hist_[this->telemetry_head_] =
      this->battery_fresh_ ? (int16_t) std::max<int32_t>(0, (int32_t) this->battery_w_ - this->written_) : INT16_MAX;
}

int32_t Controller::push_explains_() const {
  const size_t back = (this->telemetry_head_ + MAX_DELAY_TICKS - this->delay_ticks_) % MAX_DELAY_TICKS;
  return std::min<int32_t>(this->push_excess_, this->over_hist_[back]);
}

float Controller::pv_rise_() const {
  if (!this->pv_feed_forward_ || this->delay_ticks_ == 0)
    return 0.0f;
  const float now = this->pv_hist_[this->telemetry_head_];
  const float then = this->pv_hist_[(this->telemetry_head_ + MAX_DELAY_TICKS - this->delay_ticks_) % MAX_DELAY_TICKS];
  // NAN compares false, so a failed read on either side adds nothing.
  return now > then ? now - then : 0.0f;
}

void Controller::deliver_(ModbusRtu *inverter) {
  const bool wrote = inverter->write_one(reg::SETPOINT, (uint16_t) this->command_, 1);
  if (wrote)
    this->written_ = this->command_;
  this->guarded_at_ = millis();
  // Advanced whichever law is running, so switching to the predictive one starts from a
  // model that already knows what was commanded.
  this->advance_model_();
  if (!wrote) {
    // Back to what the inverter last received: integrating on a lost write winds up to the
    // cap, and a 0 here would be written by the guard as a real command.
    this->command_ = this->written_;
    return;
  }

  const uint32_t now = millis();
  if (now - this->readback_at_ < READBACK_EVERY_MS)
    return;
  this->readback_at_ = now;

  uint16_t raw;
  if (!inverter->read_one(reg::SETPOINT, &raw, 1))
    return;
  this->readback_ = (int16_t) raw;

  bool honoured = this->readback_ == this->command_;

  // The register holding our value is not proof it is being acted on: with the energy
  // manager disabled the write persists and nothing moves. Check the battery too.
  if (honoured && (this->command_ > INERT_COMMAND_W || this->command_ < -INERT_COMMAND_W)) {
    uint16_t batt_raw;
    if (inverter->read_one(reg::BATTERY_POWER, &batt_raw, 1)) {
      const int16_t batt = (int16_t) batt_raw;
      if (batt < INERT_BATTERY_W && batt > -INERT_BATTERY_W)
        honoured = false;
    }
  }

  if (honoured) {
    this->mismatches_ = 0;
    if (!this->effective_) {
      ESP_LOGI(TAG, "setpoint is being honoured again");
      this->effective_ = true;
    }
    return;
  }
  if (this->mismatches_ < MISMATCHES_BEFORE_ALARM)
    this->mismatches_++;
  if (this->mismatches_ >= MISMATCHES_BEFORE_ALARM && this->effective_) {
    this->effective_ = false;
    ESP_LOGW(TAG, "commanded %d W, register reads %d W and the battery is not moving: the "
                  "inverter is ignoring the setpoint. Check that the EMS is enabled, the "
                  "schedule slot is non-zero and AI mode is off.",
             this->command_, this->readback_);
  }
}

}  // namespace aecc
}  // namespace esphome

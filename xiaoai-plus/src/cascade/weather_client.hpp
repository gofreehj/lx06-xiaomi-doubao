#pragma once

#include <memory>
#include <string>

#include "cascade/cancel_token.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/https_stream_client.hpp"

namespace xiaoai_plus::cascade {

// Lightweight QWeather 3-day forecast tool backend (auto-handles mandatory gzip response).
class WeatherClient {
 public:
  WeatherClient(WeatherConfig cfg, std::shared_ptr<HttpsStreamClient> http_client);

  bool Enabled() const { return cfg_.enabled && !cfg_.qweather_url.empty(); }

  // Queries QWeather for location (or default_location when empty) and returns compact JSON.
  std::string GetForecast(const std::string& location, TurnCancelToken* cancel) const;

 private:
  static bool GunzipIfNeeded(const std::string& raw, std::string* out);

  WeatherConfig cfg_;
  std::shared_ptr<HttpsStreamClient> http_;
};

}  // namespace xiaoai_plus::cascade

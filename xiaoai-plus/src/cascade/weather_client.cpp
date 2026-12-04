#include "cascade/weather_client.hpp"

#include <spdlog/spdlog.h>
#include <zlib.h>

#include <map>
#include <nlohmann/json.hpp>

namespace xiaoai_plus::cascade {

WeatherClient::WeatherClient(WeatherConfig cfg, std::shared_ptr<HttpsStreamClient> http_client)
    : cfg_(std::move(cfg)), http_(std::move(http_client)) {}

bool WeatherClient::GunzipIfNeeded(const std::string& raw, std::string* out) {
  if (!out) return false;
  if (raw.size() < 2 ||
      static_cast<unsigned char>(raw[0]) != 0x1Fu ||
      static_cast<unsigned char>(raw[1]) != 0x8Bu) {
    *out = raw;
    return true;
  }
  z_stream zs {};
  if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return false;
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(raw.data()));
  zs.avail_in = static_cast<uInt>(raw.size());

  out->clear();
  uint8_t buf[4096];
  int ret = Z_OK;
  while (ret == Z_OK) {
    zs.next_out = buf;
    zs.avail_out = sizeof(buf);
    ret = inflate(&zs, Z_NO_FLUSH);
    const size_t produced = sizeof(buf) - zs.avail_out;
    if (produced > 0) {
      out->append(reinterpret_cast<const char*>(buf), produced);
    }
  }
  inflateEnd(&zs);
  return ret == Z_STREAM_END;
}

std::string WeatherClient::GetForecast(const std::string& location, TurnCancelToken* cancel) const {
  if (!Enabled() || !http_) {
    return nlohmann::json({{"error", "weather tool not enabled"}}).dump();
  }
  const std::string loc = location.empty() ? cfg_.default_location : location;
  if (loc.empty()) {
    return nlohmann::json({{"error", "missing location"}}).dump();
  }

  std::string url = cfg_.qweather_url;
  url += (url.find('?') == std::string::npos) ? "?location=" : "&location=";
  url += loc;

  std::string raw_body;
  HttpResponseMeta meta = http_->Get(url, {{"Accept-Encoding", "gzip"}}, cfg_.timeout_ms, cancel, &raw_body);

  if (meta.cancelled || (cancel && cancel->IsCancelled())) {
    return nlohmann::json({{"error", "cancelled"}}).dump();
  }
  if (meta.status_code != 200) {
    spdlog::warn("WeatherClient: QWeather HTTP {} err='{}'", meta.status_code, meta.error);
    return nlohmann::json({{"error", "weather HTTP " + std::to_string(meta.status_code)}}).dump();
  }

  std::string decoded;
  if (!GunzipIfNeeded(raw_body, &decoded)) {
    return nlohmann::json({{"error", "weather gzip decode failed"}}).dump();
  }

  try {
    auto j = nlohmann::json::parse(decoded);
    if (j.value("code", "") != "200" || !j.contains("daily") || !j["daily"].is_array()) {
      return nlohmann::json({{"error", "qweather code=" + j.value("code", "unknown")}}).dump();
    }
    nlohmann::json out = {{"location", loc}, {"daily", nlohmann::json::array()}};
    for (const auto& d : j["daily"]) {
      if (!d.is_object()) continue;
      out["daily"].push_back({
          {"date", d.value("fxDate", "")},
          {"day", d.value("textDay", "")},
          {"night", d.value("textNight", "")},
          {"temp_min", d.value("tempMin", "")},
          {"temp_max", d.value("tempMax", "")},
          {"wind", d.value("windDirDay", "") + d.value("windScaleDay", "") + "级"},
          {"humidity", d.value("humidity", "") + "%"},
      });
    }
    return out.dump();
  } catch (const std::exception& e) {
    return nlohmann::json({{"error", std::string("weather parse error: ") + e.what()}}).dump();
  }
}

}  // namespace xiaoai_plus::cascade

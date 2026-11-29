// Safe reads from JSON the services and the web view send: a key that is missing, null or of another type gives
// the default. nlohmann's value() throws type_error.302 on a null ("type must be number, but is null"), which
// stopped the game when a service sent "duration": null (crash report 11-28, after a cover change).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>
#include <nlohmann/json.hpp>

template <typename T>
inline T jv(const nlohmann::json& j, const char* key, T def) {
  if (!j.is_object()) return def;
  const auto it = j.find(key);
  if (it == j.end() || it->is_null()) return def;
  try { return it->template get<T>(); } catch (const nlohmann::json::exception&) { return def; }
}
inline std::string jv(const nlohmann::json& j, const char* key, const char* def) { return jv<std::string>(j, key, std::string(def)); }

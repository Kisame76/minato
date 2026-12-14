// The system properties (ADR-0033 decision 8, ADR-0039 decisions 4 and 9): what init keeps in the folder
// /dev/__properties__ on Android, which the runtime gives every program as Android 15 lays it out: property_info, the
// serialized tree that names each property's context, one area of 128 KiB per context, and properties_serial.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace apkrt::properties {

/// The guest path of the folder: bionic's PROP_DIRNAME. init makes it 0711, root's (property_service.cpp
/// PropertyInit, bionic's ContextsSerialized::Initialize), and every file in it 0444, root's (prop_area.cpp
/// map_prop_area_rw, CreateSerializedPropertyInfo); an app may search it and stat it, not list it
/// (private/domain.te: properties_device:dir { search getattr }).
inline constexpr const char *path = "/dev/__properties__";

/// The file `name` of the folder: "property_info", "properties_serial" or a context's area
/// ("u:object_r:build_prop:s0"); nullopt for a name the folder does not hold.
std::optional<std::string> file(std::string_view name);

/// The size of file(`name`) without writing it, for stat: 128 KiB for an area, property_info's own; nullopt as file().
std::optional<std::size_t> size_of(std::string_view name);

/// The files of the folder, as file() serves them: property_info, properties_serial, then one per context that holds
/// a property, in property_info's order.
std::vector<std::string> files();

/// `name`'s property context, as Android 15's property_contexts gives it (properties.cpp context_rules).
std::string_view context_of(std::string_view name);

/// Every property the runtime sets in one area of 128 KiB, as init would write the pre-split form: what the context
/// areas hold together (the values' view, for the tests).
std::string area();

}  // namespace apkrt::properties

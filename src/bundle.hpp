#pragma once

#include <filesystem>

// Prepare the private filesystem paths required by the bundled runtime.
std::filesystem::path runtimeRoot();

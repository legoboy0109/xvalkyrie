#pragma once
#include "core/dlc.hpp"

namespace xv::runtime::durango::winrt {
// What DownloadableContentPackageManager::FindPackages finds: an IVectorView of one
// IDownloadableContentPackage for each add-on of the title's "dlc" setting
// (runtime::installed_dlc), every one of them licensed. Empty when the setting names none.
void *dlc_packages();
// One of them: the IDownloadableContentPackage of an add-on, with one reference.
void *dlc_package(const Dlc &dlc);
} // namespace xv::runtime::durango::winrt

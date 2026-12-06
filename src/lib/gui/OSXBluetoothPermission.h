#pragma once

#include <functional>

class QObject;

namespace orbit::bluetooth {
enum class State { Starting, Ready, PermissionNeeded, Denied, Off, Unsupported };
bool permissionNeedsRequest();
QObject *watchPermission(QObject *parent, std::function<void(State)> stateChanged);
}

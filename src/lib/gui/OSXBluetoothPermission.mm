#include "OSXBluetoothPermission.h"

#import <CoreBluetooth/CoreBluetooth.h>

#include <QObject>
#include <utility>

@interface OrbitBluetoothPermissionDelegate : NSObject <CBCentralManagerDelegate>
@property(nonatomic, copy) void (^stateChanged)(orbit::bluetooth::State);
@end

@implementation OrbitBluetoothPermissionDelegate
- (void)centralManagerDidUpdateState:(CBCentralManager *)manager
{
  using orbit::bluetooth::State;
  if (self.stateChanged == nil)
    return;
  const auto authorization = CBCentralManager.authorization;
  if (authorization == CBManagerAuthorizationDenied || authorization == CBManagerAuthorizationRestricted ||
      manager.state == CBManagerStateUnauthorized)
    self.stateChanged(State::Denied);
  else if (authorization == CBManagerAuthorizationNotDetermined)
    self.stateChanged(State::PermissionNeeded);
  else if (manager.state == CBManagerStatePoweredOff)
    self.stateChanged(State::Off);
  else if (manager.state == CBManagerStateUnsupported)
    self.stateChanged(State::Unsupported);
  else
    self.stateChanged(manager.state == CBManagerStatePoweredOn ? State::Ready : State::Starting);
}
@end

namespace orbit::bluetooth {
namespace {
class PermissionWatch final : public QObject
{
public:
  PermissionWatch(QObject *parent, std::function<void(State)> stateChanged) : QObject(parent)
  {
    m_delegate = [[OrbitBluetoothPermissionDelegate alloc] init];
    m_delegate.stateChanged = ^(State state) {
      stateChanged(state);
    };
    m_manager = [[CBCentralManager alloc] initWithDelegate:m_delegate queue:nil
                                                  options:@{CBCentralManagerOptionShowPowerAlertKey: @NO}];
  }

  ~PermissionWatch() override
  {
    m_delegate.stateChanged = nil;
    m_manager.delegate = nil;
  }

private:
  OrbitBluetoothPermissionDelegate *m_delegate;
  CBCentralManager *m_manager;
};
} // namespace

bool permissionNeedsRequest()
{
  return CBCentralManager.authorization == CBManagerAuthorizationNotDetermined;
}

QObject *watchPermission(QObject *parent, std::function<void(State)> stateChanged)
{
  return new PermissionWatch(parent, std::move(stateChanged));
}
} // namespace orbit::bluetooth

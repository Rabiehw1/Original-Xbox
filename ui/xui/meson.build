coppermine_ss.add(files(
  'actions.cc',
  'animation.cc',
  'compat.cc',
  'dashboard-exit.cc',
  'debug.cc',
  'font-manager.cc',
  'gl-helpers.cc',
  'input-manager.cc',
  'main-menu.cc',
  'saves-view.cc',
  'main.cc',
  'misc.cc',
  'menubar.cc',
  'monitor.cc',
  'notifications.cc',
  'popup-menu.cc',
  'reporting.cc',
  'scene-components.cc',
  'scene-manager.cc',
  'scene.cc',
  'snapshot-manager.cc',
  'viewport-manager.cc',
  'welcome.cc',
  'launcher.cc',
  'widgets.cc',
))

coppermine_ss.add([curl, files('github-issue.cc', 'log-upload.cc')])

if host_os == 'windows'
  coppermine_ss.add(files('update.cc', 'win32-dxgi-present.cc'))
endif

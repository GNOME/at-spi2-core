testapp = executable('test-application',
                     'test-application.c',
                     include_directories: root_inc,
                     dependencies: [ atspi_dep ],
                    )

memory = executable('memory',
                    'memory.c',
                    include_directories: root_inc,
                    dependencies: [ atspi_dep ],
                   )

test(
  'memory',
  memory,
  depends: testapp,
  is_parallel: false,
)

device_callbacks = executable('device-callbacks',
                              'device-callbacks.c',
                              include_directories: root_inc,
                              dependencies: [ atspi_dep ],
                             )

test('device-callbacks', device_callbacks)

if x11_dep.found()
  device_x11_lock_keys = executable('device-x11-lock-keys',
                                    'device-x11-lock-keys.c',
                                    include_directories: root_inc,
                                    dependencies: [ atspi_dep, x11_deps ],
                                   )

  test('device-x11-lock-keys', device_x11_lock_keys)
endif

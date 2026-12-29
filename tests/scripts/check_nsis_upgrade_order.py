"""Validate upgrade ordering in the actual CPack-generated NSIS program."""
import pathlib
import sys

script = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8-sig")
prepare = script.index('Section "-Prepare Sunshine upgrade"')
payload = script.index('Section "Sunshine" application')
assert prepare < payload, "service stop must precede every component payload"
assert script.index('ReserveFile "NSIS.InstallOptions.ini"') < prepare
init = script.split('Function .onInit', 1)[1].split('FunctionEnd', 1)[0]
assert 'StrCmp "OFF" "ON" 0 inst' in init, "old uninstaller must be bypassed"
assert '-Action Prepare' not in init, "opening the wizard must not stop streaming"
core = script.split('Section "-Core installation"', 1)[1].split('SectionEnd', 1)[0]
assert '-Action install -Silent' in core
assert '-Action install\'' not in core, "setup must be noninteractive after disconnection"
assert core.index('sunshine_setup_succeeded:') < core.index('-Action Complete')
assert 'Function .onInstFailed' in script
assert '!define MUI_CUSTOMFUNCTION_ABORT SunshineRecoverUpgrade' in script
assert 'RequestExecutionLevel admin' in script
print('PASS: elevation, no early uninstall/stop, pre-component stop, unattended setup, completion and recovery hooks')

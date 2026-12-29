# NSIS Packaging
# see options at: https://cmake.org/cmake/help/latest/cpack_gen/nsis.html

set(CPACK_NSIS_INSTALLED_ICON_NAME "${PROJECT__DIR}\\\\${PROJECT_EXE}")

# Enable detailed logging only on AMD64
if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64")
    set(NSIS_LOGSET_COMMAND "LogSet on")
else()
    set(NSIS_LOGSET_COMMAND "")
endif()

# Extra install commands
# Runs the main setup script which handles all installation tasks
SET(CPACK_NSIS_EXTRA_INSTALL_COMMANDS
        "${CPACK_NSIS_EXTRA_INSTALL_COMMANDS}
        ${NSIS_LOGSET_COMMAND}
        nsExec::ExecToLog \
          'powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass \
          -File \\\"$INSTDIR\\\\scripts\\\\sunshine-setup.ps1\\\" -Action install -Silent'
        Pop $0
        StrCmp $0 \\\"0\\\" sunshine_setup_succeeded
        Call SunshineRecoverUpgrade
        SetErrorLevel 1
        Abort \\\"Sunshine setup failed; recovery attempted. See setup logs.\\\"
        sunshine_setup_succeeded:
        nsExec::ExecToLog 'powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \\\"$PLUGINSDIR\\\\sunshine-upgrade.ps1\\\" -Action Complete -RootDir \\\"$INSTDIR\\\" -StatePath \\\"$PLUGINSDIR\\\\sunshine-upgrade.json\\\"'
        Pop $0
        StrCmp $0 \\\"0\\\" install_done
        Call SunshineRecoverUpgrade
        SetErrorLevel 1
        Abort \\\"Sunshine upgrade completion failed; recovery attempted.\\\"
        install_done:
        ")

# Extra uninstall commands
# Runs the main setup script which handles all uninstallation tasks
set(CPACK_NSIS_EXTRA_UNINSTALL_COMMANDS
        "${CPACK_NSIS_EXTRA_UNINSTALL_COMMANDS}
        ${NSIS_LOGSET_COMMAND}
        nsExec::ExecToLog \
          'powershell -ExecutionPolicy Bypass \
          -File \\\"$INSTDIR\\\\scripts\\\\sunshine-setup.ps1\\\" -Action uninstall'
        MessageBox MB_YESNO|MB_ICONQUESTION \
          'Do you want to remove $INSTDIR (this includes the configuration, cover images, and settings)?' \
          /SD IDNO IDNO no_delete
          RMDir /r \\\"$INSTDIR\\\"; skipped if no
        no_delete:
        ")

# Adding an option for the start menu
set(CPACK_NSIS_MODIFY_PATH OFF)
set(CPACK_NSIS_EXECUTABLES_DIRECTORY ".")
# This will be shown on the installed apps Windows settings
set(CPACK_NSIS_INSTALLED_ICON_NAME "${CMAKE_PROJECT_NAME}.exe")
set(CPACK_NSIS_CREATE_ICONS_EXTRA
        "${CPACK_NSIS_CREATE_ICONS_EXTRA}
        SetOutPath '\$INSTDIR'
        CreateShortCut '\$SMPROGRAMS\\\\$STARTMENU_FOLDER\\\\${CMAKE_PROJECT_NAME}.lnk' \
            '\$INSTDIR\\\\${CMAKE_PROJECT_NAME}.exe' '--shortcut'
        ")
set(CPACK_NSIS_DELETE_ICONS_EXTRA
        "${CPACK_NSIS_DELETE_ICONS_EXTRA}
        Delete '\$SMPROGRAMS\\\\$MUI_TEMP\\\\${CMAKE_PROJECT_NAME}.lnk'
        ")

# Checking for previous installed versions
set(CPACK_NSIS_ENABLE_UNINSTALL_BEFORE_INSTALL "OFF")

# Keep the stock template, inserting only a pre-component transaction section.
# In component installers CPack's normal preinstall hook is after file extraction.
file(READ "${CMAKE_ROOT}/Modules/Internal/CPack/NSIS.template.in" _sunshine_nsis_template)
string(REPLACE "!include \"MUI.nsh\""
    "!include \"MUI.nsh\"\n!define MUI_CUSTOMFUNCTION_ABORT SunshineRecoverUpgrade"
    _sunshine_nsis_template "${_sunshine_nsis_template}")
string(FIND "${_sunshine_nsis_template}" "@CPACK_NSIS_COMPONENT_SECTIONS@" _sunshine_component_marker)
if(_sunshine_component_marker EQUAL -1)
    message(FATAL_ERROR "CPack NSIS template changed: missing component insertion point")
endif()
file(READ "${CMAKE_CURRENT_LIST_DIR}/windows_upgrade.nsh.in" _sunshine_upgrade_section)
file(TO_NATIVE_PATH "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/misc/sunshine-upgrade.ps1" SUNSHINE_UPGRADE_SCRIPT_NATIVE)
string(CONFIGURE "${_sunshine_upgrade_section}" _sunshine_upgrade_section @ONLY)
string(REPLACE "@CPACK_NSIS_COMPONENT_SECTIONS@"
    "${_sunshine_upgrade_section}\n@CPACK_NSIS_COMPONENT_SECTIONS@"
    _sunshine_nsis_template "${_sunshine_nsis_template}")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/nsis-upgrade-template")
file(WRITE "${CMAKE_BINARY_DIR}/nsis-upgrade-template/NSIS.template.in" "${_sunshine_nsis_template}")
set(CPACK_MODULE_PATH "${CMAKE_BINARY_DIR}/nsis-upgrade-template;${CMAKE_MODULE_PATH}")

set(CPACK_NSIS_HELP_LINK "https://docs.lizardbyte.dev/projects/sunshine/latest/md_docs_2getting__started.html")
set(CPACK_NSIS_URL_INFO_ABOUT "${CMAKE_PROJECT_HOMEPAGE_URL}")
set(CPACK_NSIS_CONTACT "${CMAKE_PROJECT_HOMEPAGE_URL}/support")

set(CPACK_NSIS_MENU_LINKS
        "https://docs.lizardbyte.dev/projects/sunshine" "Sunshine documentation"
        "https://app.lizardbyte.dev" "LizardByte Web Site"
        "https://app.lizardbyte.dev/support" "LizardByte Support")
set(CPACK_NSIS_MANIFEST_DPI_AWARE true)

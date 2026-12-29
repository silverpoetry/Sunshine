/** @file stream_lifecycle_client.c
 * @brief Native Moonlight client that can abandon startup immediately after RTSP.
 */
#include "Limelight.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

static ULONGLONG stageStart;  ///< Monotonic start time of the current connection stage.

/** @brief Record the beginning of a native connection stage. @param stage Stage identifier. */
static void starting(int stage) {
  stageStart = GetTickCount64();
  printf("stage_start=%s\n", LiGetStageName(stage));
}

/** @brief Complete a stage, optionally simulating a lost client after RTSP. @param stage Stage identifier. */
static void complete(int stage) {
  if (stage == STAGE_RTSP_HANDSHAKE && getenv("SUNSHINE_TEST_ABANDON_RTSP")) {
    puts("abandoned_after_rtsp");
    fflush(stdout);
    ExitProcess(0);
  }
  printf("stage_complete=%s elapsed_ms=%llu\n", LiGetStageName(stage), (unsigned long long) (GetTickCount64() - stageStart));
}

/** @brief Report connection failure. @param stage Stage identifier. @param error Native error code. */
static void failed(int stage, int error) {
  printf("stage_failed=%s error=%d\n", LiGetStageName(stage), error);
}

/** @brief Print non-secret protocol timings. @param format Native log format. */
static void log_message(const char *format, ...) {
  if (strstr(format, "RTSP timing") || strstr(format, "connection reuse")) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
  }
}

/** @brief Run a real native handshake. @param argc Argument count. @param argv Host, version, RTSP URL and ephemeral test key. @return Zero on success. */
int main(int argc, char **argv) {
  if (argc != 5) {
    return 2;
  }
  SERVER_INFORMATION server;
  STREAM_CONFIGURATION stream;
  CONNECTION_LISTENER_CALLBACKS listener = {0};
  LiInitializeServerInformation(&server);
  LiInitializeStreamConfiguration(&stream);
  server.address = argv[1];
  server.serverInfoAppVersion = argv[2];
  server.rtspSessionUrl = argv[3];
  server.serverInfoGfeVersion = "3.23.0.74";
  server.serverCodecModeSupport = SCM_H264;
  stream.width = 1280;
  stream.height = 720;
  stream.fps = 60;
  stream.bitrate = 10000;
  stream.packetSize = 1024;
  stream.streamingRemotely = STREAM_CFG_LOCAL;
  stream.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
  stream.supportedVideoFormats = VIDEO_FORMAT_H264;
  for (int i = 0; i < 16; i++) {
    unsigned byte;
    if (sscanf(argv[4] + i * 2, "%2x", &byte) != 1) {
      return 2;
    }
    stream.remoteInputAesKey[i] = (char) byte;
  }
  stream.remoteInputAesIv[3] = 1;
  listener.stageStarting = starting;
  listener.stageComplete = complete;
  listener.stageFailed = failed;
  listener.logMessage = log_message;
  int result = LiStartConnection(&server, &stream, &listener, NULL, NULL, NULL, 0, NULL, 0);
  printf("start_result=%d\n", result);
  if (result == 0) {
    fflush(stdout);
    Sleep(getenv("SUNSHINE_TEST_HOLD_SESSION") ? 6500 : 250);
    LiStopConnection();
  }
  return result == 0 ? 0 : 1;
}

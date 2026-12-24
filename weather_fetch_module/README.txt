NOAA AWC weather retrieval module

Files:
  weather_fetch.h  Public interface and result structures
  weather_fetch.c  libcurl HTTPS transport and JSON extraction
  weather_test.c  Standalone METAR/TAF test program

Build on FreeBSD:
  cc -std=c17 -O2 -Wall -Wextra -Wpedantic \
      $(curl-config --cflags) \
      -o weather_test weather_test.c weather_fetch.c \
      $(curl-config --libs)

Run:
  ./weather_test
  ./weather_test EGLL EGLF EGUF

The program defaults to EGLL, EGLF and EGUF. Call weather_init() once before
requests and weather_cleanup() once at shutdown. Free each weather_result with
weather_result_free(). The result's reports array has one entry per requested
station; found == 0 means that no report for that station was present in the
successful response.

The module is intentionally independent of the station catalogue and Telegram.
It requests current reports (no historical hours parameter), verifies TLS,
uses a 10-second connection timeout and 30-second total timeout, and limits
response bodies to 8 MiB.

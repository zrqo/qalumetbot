CC?=cc
CFLAGS?=-O2 -std=c17 -Wall -Wextra -Wpedantic
LDLIBS?=-lm

CURL_CFLAGS!=curl-config --cflags
CURL_LIBS!=curl-config --libs

.PHONY: all clean

all: station_import station_lookup station_enrich weather_fetch_module/weather_test weather_near qalumetbot

station_import: station_import.c
	$(CC) $(CFLAGS) -o $@ station_import.c $(LDLIBS)

station_lookup: station_lookup.c
	$(CC) $(CFLAGS) -o $@ station_lookup.c $(LDLIBS)

station_enrich: station_enrich.c
	$(CC) $(CFLAGS) -o $@ station_enrich.c $(LDLIBS)

station_catalogue.o: station_catalogue.c station_catalogue.h
	$(CC) $(CFLAGS) -c station_catalogue.c -o $@

weather_fetch.o: weather_fetch_module/weather_fetch.c weather_fetch_module/weather_fetch.h
	$(CC) $(CFLAGS) $(CURL_CFLAGS) -c weather_fetch_module/weather_fetch.c -o $@

weather_cache.o: weather_cache.c weather_cache.h weather_fetch_module/weather_fetch.h
	$(CC) $(CFLAGS) $(CURL_CFLAGS) -c weather_cache.c -o $@

near_weather.o: near_weather.c near_weather.h station_catalogue.h weather_cache.h weather_fetch_module/weather_fetch.h
	$(CC) $(CFLAGS) -c near_weather.c -o $@

weather_fetch_module/weather_test: weather_fetch_module/weather_test.c weather_fetch_module/weather_fetch.c weather_fetch_module/weather_fetch.h
	$(CC) $(CFLAGS) $(CURL_CFLAGS) -o $@ weather_fetch_module/weather_test.c weather_fetch_module/weather_fetch.c $(CURL_LIBS)

weather_near: weather_near.c station_catalogue.o near_weather.o weather_fetch.o weather_cache.o
	$(CC) $(CFLAGS) -o $@ weather_near.c station_catalogue.o near_weather.o weather_fetch.o weather_cache.o $(CURL_LIBS) $(LDLIBS) -lz

qalumetbot: qalumetbot.c station_catalogue.o near_weather.o weather_fetch.o weather_cache.o telegram.o
	$(CC) $(CFLAGS) -o $@ qalumetbot.c station_catalogue.o near_weather.o weather_fetch.o weather_cache.o telegram.o $(CURL_LIBS) $(LDLIBS) -lz

telegram.o: telegram.c telegram.h
	$(CC) $(CFLAGS) $(CURL_CFLAGS) -c telegram.c -o $@

clean:
	rm -f station_import station_lookup station_enrich station_catalogue.o weather_fetch.o weather_cache.o near_weather.o weather_near qalumetbot weather_fetch_module/weather_test telegram.o

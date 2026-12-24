CC?=cc
CFLAGS?=-O2 -std=c17 -Wall -Wextra -Wpedantic
LDLIBS?=-lm

CURL_CFLAGS!=curl-config --cflags
CURL_LIBS!=curl-config --libs

NOAA_STATIONS_URL?=https://aviationweather.gov/data/cache/stations.cache.json.gz
OURAIRPORTS_URL?=https://davidmegginson.github.io/ourairports-data/airports.csv

.PHONY: all data update-data clean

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

data: data/stations.enriched.bin

data/stations.cache.json.gz:
	mkdir -p data
	curl -fLo $@.tmp "$(NOAA_STATIONS_URL)"
	mv $@.tmp $@

data/airports.csv:
	mkdir -p data
	curl -fLo $@.tmp "$(OURAIRPORTS_URL)"
	mv $@.tmp $@

data/stations.bin: station_import data/stations.cache.json.gz
	gzcat data/stations.cache.json.gz | ./station_import $@.tmp
	mv $@.tmp $@

data/stations.enriched.bin: station_enrich data/stations.bin data/airports.csv
	./station_enrich data/stations.bin data/airports.csv $@.tmp
	mv $@.tmp $@

update-data: station_import station_enrich
	mkdir -p data
	curl -fLo data/stations.cache.json.gz.tmp "$(NOAA_STATIONS_URL)"
	mv data/stations.cache.json.gz.tmp data/stations.cache.json.gz
	curl -fLo data/airports.csv.tmp "$(OURAIRPORTS_URL)"
	mv data/airports.csv.tmp data/airports.csv
	gzcat data/stations.cache.json.gz | ./station_import data/stations.bin.tmp
	mv data/stations.bin.tmp data/stations.bin
	./station_enrich data/stations.bin data/airports.csv data/stations.enriched.bin.tmp
	mv data/stations.enriched.bin.tmp data/stations.enriched.bin

clean:
	rm -f station_import station_lookup station_enrich station_catalogue.o weather_fetch.o weather_cache.o near_weather.o weather_near qalumetbot weather_fetch_module/weather_test telegram.o data/*.tmp

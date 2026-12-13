# GDALPolygonize vs Contrek — Multiclass Benchmark

This benchmark compares **Contrek** and **GDALPolygonize** when extracting polygons for all raster classes in a single run.

Contrek uses a stripe-based, progressive contour extraction and merging pipeline. Both implementations write their results directly to PostGIS, allowing performance measurements and independent topological validation on large classified rasters.

## Test configuration

- **Input:** single-band, byte-valued, classified GeoTIFFs (including palette-indexed rasters).
- **Classes:** all source pixel values.
- **Connectivity:** 4 or 8 in both implementations. On connectivity 4 Contrek uses `topology: :planar`.
- **GDAL version:** 3.11.4.
- **Contrek:** `multiclass: true`, stripe height of 200 pixels.
- **Output:** PostGIS polygons with class values and holes.
- **Timing:** wall-clock execution time, including output writing.
- **Memory:** peak resident memory of each benchmark process, excluding the PostgreSQL server.

## Docker setup

From the project root directory, run:

```bash
sudo docker compose build test
sudo docker compose run test
```

The PostgreSQL/PostGIS service is automatically started by Docker Compose.

By default, PostgreSQL stores its data in `./tmp/postgis`. For large datasets, a different storage location can be configured by creating a `.env` file in the project root:

```dotenv
POSTGIS_DATA_PATH=/path/to/postgis
```

Polygon data and spatial indexes may require substantial disk space.

## Download the datasets

From the project root directory, run:

```bash
cd images

# ESA WorldCover 2021 v200 — Italy (36,000 × 36,000)
wget -c 'https://esa-worldcover.s3.eu-central-1.amazonaws.com/v200/2021/map/ESA_WorldCover_10m_2021_v200_N42E009_Map.tif'

# ESA WorldCover 2021 v200 — Amazon (36,000 × 36,000)
wget -c 'https://esa-worldcover.s3.eu-central-1.amazonaws.com/v200/2021/map/ESA_WorldCover_10m_2021_v200_S03W060_Map.tif'

# NOAA C-CAP 2021 — full CONUS raster (154,951 × 97,470)
wget -c 'https://ocmgeodatastor1.blob.core.windows.net/ccap/bulk_download/C-CAP_Regional_30-meter_Data/C-CAP_Regional_Land_Cover_Classification/CONUS/conus_2021_ccap_landcover.tif'
```

Data sources:

- ESA WorldCover: https://esa-worldcover.org/en/data-access
- NOAA C-CAP: https://coast.noaa.gov/digitalcoast/data/ccapregional.html

## Build the benchmark

From the project root directory:

```bash
cd test
./cpp_test.sh
cd build
./gdal_test_multiclass --help
```

Or, if the project is already built:

```bash
cd test/build
make -j
```

## Run the benchmarks

From the `test/build` directory:

```bash
# Italy
./gdal_test_multiclass --image ESA_WorldCover_10m_2021_v200_N42E009_Map.tif --connectivity 4 --stripe-height 200

# Amazon
./gdal_test_multiclass --image ESA_WorldCover_10m_2021_v200_S03W060_Map.tif --connectivity 4 --stripe-height 200

# Full CONUS (~15.1 billion pixels)
./gdal_test_multiclass --image conus_2021_ccap_landcover.tif --connectivity 4 --stripe-height 200
```

Use `--connectivity 8` to run the same benchmarks with 8-connectivity.

The executable generates an HTML performance report named `cpp_postgis_benchmark_results.html` and stores the polygons in two PostGIS tables:

- `contrek_polygons`
- `gdal_polygons`

Both tables contain polygon geometries in raster pixel coordinates and their original raster class values. Each complete benchmark replaces both tables. Run the validation before starting another benchmark.

## Topological validation

The `compare_postgis.py` script performs an independent topological comparison using PostGIS.

From the `test` directory, run:

```bash
python3 compare_postgis.py --report comparison.json
```

The comparison checks exterior polygon and interior ring counts, geometry validity, raster class values, topological equivalence (`ST_Equals`) and geometry multiplicity.

All polygons are checked in both directions, independently of polygon order, ring orientation and starting vertices. No geometric tolerance, simplification or sampling is applied.

Validation runs in batches of 100,000 polygons by default. The batch size can be changed with `--batch-size`. An interrupted validation (CTRL-C)can be resumed using:

```bash
python3 compare_postgis.py --report comparison.json --resume
```

The database tables must remain unchanged between validation sessions.

Contrek passed exhaustive bidirectional topology validation against GDAL on all three datasets (Amazon, Italy and CONUS), achieving 100% topological equivalence across 123,911,640 polygons, with zero invalid geometries, zero missing polygons and zero multiplicity mismatches.

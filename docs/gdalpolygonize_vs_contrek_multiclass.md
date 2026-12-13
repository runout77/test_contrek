# GDALPolygonize vs Contrek — Multiclass Benchmark

This benchmark compares **Contrek** and **GDALPolygonize** when extracting polygons for all raster classes in a single run.

Contrek uses a stripe-based, progressive contour extraction and merging pipeline. Both implementations write their results directly to PostGIS for 4-connectivity and to GeoJSON for 8-connectivity, allowing performance measurements and independent topological comparison on large classified rasters.

## Test configuration

- **Input:** single-band, byte-valued, classified GeoTIFFs (including palette-indexed rasters).
- **Classes:** all source pixel values.
- **Connectivity:** 4 or 8 in both implementations. For 4-connectivity, Contrek uses `topology: :planar`.
- **GDAL version:** 3.11.4.
- **Contrek:** `multiclass: true`, stripe height of 200 pixels.
- **Output:** PostGIS (4-connectivity) or GeoJSON (8-connectivity), with class values and holes.
- **Timing:** wall-clock execution time, including output writing.
- **Memory:** peak resident memory of each benchmark process, excluding the PostgreSQL server for PostGIS benchmarks.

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

### 4-connectivity — PostGIS

From the `test/build` directory:

```bash
# Italy
./gdal_test_multiclass --image ESA_WorldCover_10m_2021_v200_N42E009_Map.tif --connectivity 4 --stripe-height 200

# Amazon
./gdal_test_multiclass --image ESA_WorldCover_10m_2021_v200_S03W060_Map.tif --connectivity 4 --stripe-height 200

# Full CONUS (~15.1 billion pixels)
./gdal_test_multiclass --image conus_2021_ccap_landcover.tif --connectivity 4 --stripe-height 200
```

The executable generates an HTML performance report named `cpp_postgis_benchmark_results.html` and stores the polygons in two PostGIS tables:

- `contrek_polygons`
- `gdal_polygons`

Both tables contain polygon geometries in raster pixel coordinates and their original raster class values. Each complete benchmark replaces both tables. Run the validation before starting another benchmark.

### 8-connectivity — GeoJSON

From the `test/build` directory:

```bash
# Italy
./gdal_test_multiclass --image ESA_WorldCover_10m_2021_v200_N42E009_Map.tif --connectivity 8 --geojson --stripe-height 200

# Amazon
./gdal_test_multiclass --image ESA_WorldCover_10m_2021_v200_S03W060_Map.tif --connectivity 8 --geojson --stripe-height 200

# Full CONUS (~15.1 billion pixels)
./gdal_test_multiclass --image conus_2021_ccap_landcover.tif --connectivity 8 --geojson --stripe-height 200
```

The executable writes the polygon outputs to GeoJSON files and generates an HTML performance report. Large GeoJSON outputs may require substantial disk space.

## Performance results (AMD Ryzen 7 3700X 8 cores / 16 threads, 3.6 GHz)

The generated HTML report is available **[HERE](https://runout77.github.io/test_contrek/cpp_benchmark_results_multiclass.html)**

## Topological validation (4-connectivity)

The `compare_postgis.py` script performs an independent topological comparison using PostGIS.

From the `test` directory, run:

```bash
python3 compare_postgis.py --report comparison.json
```

The comparison checks exterior polygon and interior ring counts, geometry validity, raster class values, topological equivalence (`ST_Equals`) and geometry multiplicity.

All polygons are checked in both directions, independently of polygon order, ring orientation and starting vertices. No geometric tolerance, simplification or sampling is applied.

Validation runs in batches of 100,000 polygons by default. The batch size can be changed with `--batch-size`. An interrupted validation (CTRL-C) can be resumed using:

```bash
python3 compare_postgis.py --report comparison.json --resume
```

The database tables must remain unchanged between validation sessions.

For 4-connectivity, Contrek passed exhaustive bidirectional topology validation against GDAL on all three datasets (Amazon, Italy and CONUS), achieving **100% topological equivalence across 123,911,640 polygons**, with zero invalid geometries, zero missing polygons and zero multiplicity mismatches.

## GeoJSON Comparison (8-connectivity)

With 8-connectivity, both Contrek and GDAL may produce geometries that are invalid according to OGC rules. For this reason, the comparison is performed using GeoJSON output rather than PostGIS validation.

Run the benchmark with the `--connectivity 8` and `--geojson` options.

The `compare_geojson_topology.py` script compares geometries on the integer raster grid using GEOS topological equality. Geometry validity is reported separately and does not automatically cause the comparison to fail. Topological equality checks on invalid geometries are subject to GEOS limitations.

Install Shapely and Rasterio:

```bash
apt update
apt install python3.12-venv
python3 -m venv .venv
source .venv/bin/activate
python -m pip install shapely rasterio
```

For example, from the `test` directory, run:

```bash
python3 compare_geojson_topology.py \
  build/contrek_ESA_WorldCover_10m_2021_v200_S03W060_Map.tif.geojson \
  build/gdal_multiclass_ESA_WorldCover_10m_2021_v200_S03W060_Map.tif.geojson \
  --raster ../images/ESA_WorldCover_10m_2021_v200_S03W060_Map.tif \
  --report comparison
```

Outputs:

- `comparison.txt` — summary and discrepancies.
- `comparison.json` — structured results.

The comparison is independent of feature order, ring orientation and starting vertices. No geometry repair is applied.

The comparator loads both GeoJSON files into memory and may require substantial RAM for large datasets.

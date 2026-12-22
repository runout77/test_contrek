# Contrek vs Terrio Polygonize — multiclass raster benchmark

Native C++ Contrek and the native Terrio CLI, on the same single-band Byte
TIFF/GeoTIFF. Both write GeoJSON and include every raster class (including
NoData). Default connectivity is 4; use `--connectivity 8` for the other mode.

## Docker setup

From the project root directory, run:

```bash
sudo docker compose build test
sudo docker compose run test
```

## Install Terrio

From the project root directory, run:

```bash
./scripts/setup_terrio.sh
export PATH="$HOME/.local/bin:$HOME/.cargo/bin:$PATH"
```

Verify installation
```bash
terrio --version
terrio polygonize --help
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
./terrio_test_multiclass --help
```

Or, if the project is already built:

```bash
cd test/build
make -j
```

## Run the benchmarks (4-connectivity example)

From the `test/build` directory:

```bash
# Amazon
./terrio_test_multiclass --image ESA_WorldCover_10m_2021_v200_S03W060_Map.tif --connectivity 4 --stripe-height 200
```

The executable generates an HTML performance report named `cpp_terrio_benchmark_results.html` and stores the polygons in two geojson files:

- contrek_ESA_WorldCover_10m_2021_v200_S03W060_Map.tif.geojson
- terrio_ESA_WorldCover_10m_2021_v200_S03W060_Map.tif.geojson


## Performance results (AMD Ryzen 7 3700X 8 cores / 16 threads, 3.6 GHz)

The generated HTML report is available **[HERE](https://runout77.github.io/test_contrek/benchmarks/cpp_terrio_benchmark_results.html)**

## Topological validation

The `compare_geojson_topology.py` script compares geometries on the integer raster grid using GEOS topological equality.

Install Shapely and Rasterio:

```bash
apt update && \
apt install -y python3.12-venv && \
python3 -m venv .venv && \
source .venv/bin/activate && \
python -m pip install shapely rasterio
```

For example, from the `test` directory, run:

```bash
python3 compare_geojson_topology.py \
  build/contrek_ESA_WorldCover_10m_2021_v200_S03W060_Map.tif.geojson \
  build/terrio_ESA_WorldCover_10m_2021_v200_S03W060_Map.tif.geojson \
  --raster ../images/ESA_WorldCover_10m_2021_v200_S03W060_Map.tif \
  --report comparison
```

to get two files, `comparison.txt` (summary and discrepancies) and `comparison.json` (structured results).
On the Amazon dataset, Contrek and Terrio achieved 100% topological equivalence across 424,104 polygons and 280,691 interior rings, with zero invalid geometries and identical class counts.

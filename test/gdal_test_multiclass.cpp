//https://mapshaper.org/ => viewer
#include <iostream>
#include <vector>
#include <string>
#include <chrono>
#include <iomanip>
#include <sys/resource.h>
#include <fstream>
#include <spng.h>
#include <unistd.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <cstdint>
#include <stdexcept>
#include <memory>
#include <cstdio>
#include <cmath>
#include <limits>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <libpq-fe.h>
#include <functional>
#include <list>

// Include GDAL & OGR Header
#include "gdal_priv.h"
#include "gdal_alg.h"
#include "ogrsf_frmts.h"

#include "ContrekApi.h"
#include "polygon/finder/VerticalPolygonFinder.h"
#include "polygon/finder/concurrent/VerticalMerger.h"
#include "polygon/finder/concurrent/StreamingMerger.h"
#include "polygon/finder/concurrent/SvgStreamingMerger.h"
#include "polygon/finder/concurrent/GeoJsonStreamingMerger.h"
#include "polygon/finder/concurrent/CallbackStreamingMerger.h"
#include "polygon/bitmaps/streaming/PngSource.h"
#include "polygon/bitmaps/streaming/TiffSource.h"
#include "polygon/bitmaps/streaming/RasterStreamer.h"

struct ImageInfo {
  std::string name;
  int w;
  int h;
};

struct BenchResult {
  std::string name;
  double c_time;
  double c_ram;
  long long c_external;
  long long c_holes;
  double g_time;  
  double g_ram;
  long long g_external;
  long long g_holes;
  int w;
  int h;
};

struct EngineMetrics {
  double time_ms;
  double ram_mb;
  long long external;
  long long holes;
};

double get_peak_rss() {
  struct rusage r_usage;
  getrusage(RUSAGE_SELF, &r_usage);
#ifdef __APPLE__
  return r_usage.ru_maxrss / (1024.0 * 1024.0);
#else
  return r_usage.ru_maxrss / 1024.0;
#endif
}

double now_ms() {
  return std::chrono::duration<double, std::milli>(
    std::chrono::high_resolution_clock::now().time_since_epoch()
  ).count();
}

struct PolyMetrics {
  long long external = 0;
  long long holes = 0;
};

PolyMetrics count_polygons_and_holes_gdal(const std::string& geojson_path) {
  PolyMetrics metrics{};
  CPLSetConfigOption("OGR_GEOJSON_MAX_OBJ_SIZE", "0");
  auto* dataset = (GDALDataset*)GDALOpenEx(
    geojson_path.c_str(),
    GDAL_OF_VECTOR | GDAL_OF_READONLY,
    nullptr,
    nullptr,
    nullptr
  );
  if (!dataset) {
    std::cerr << "[ERR] Unable open GeoJSON by GDAL: " << geojson_path << std::endl;
    return metrics;
  }
  OGRLayer* layer = dataset->GetLayer(0);
  if (layer) {
    layer->ResetReading();
    while (OGRFeature* feature = layer->GetNextFeature()) {
      OGRGeometry* geom = feature->GetGeometryRef();
      if (geom != nullptr) {
        OGRwkbGeometryType type = wkbFlatten(geom->getGeometryType());
        if (type == wkbPolygon) {
          auto* poly = (OGRPolygon*)geom;
          metrics.external++;
          metrics.holes += poly->getNumInteriorRings();
        }
        else if (type == wkbMultiPolygon) {
          auto* multiPoly = (OGRMultiPolygon*)geom;
          int subGeomCount = multiPoly->getNumGeometries();
          for (int i = 0; i < subGeomCount; ++i) {
            auto* poly = (OGRPolygon*)multiPoly->getGeometryRef(i);
            if (poly) {
              metrics.external++;
              metrics.holes += poly->getNumInteriorRings();
            }
          }
        }
      }
      OGRFeature::DestroyFeature(feature);
    }
  }
  GDALClose(dataset);
  return metrics;
}


// Dedicated benchmark tables: each PostGIS run replaces the corresponding table.
class PgConnection {
 public:
  std::unique_ptr<PGconn, decltype(&PQfinish)> conn{PQconnectdb(""), PQfinish};
  PgConnection() {
    if (!conn || PQstatus(conn.get()) != CONNECTION_OK)
      throw std::runtime_error(conn ? PQerrorMessage(conn.get()) : "PQconnectdb failed");
  }
  using Result = std::unique_ptr<PGresult, decltype(&PQclear)>;
  Result exec(const std::string& sql, ExecStatusType expected = PGRES_COMMAND_OK) {
    Result r(PQexec(conn.get(), sql.c_str()), PQclear);
    if (!r || PQresultStatus(r.get()) != expected)
      throw std::runtime_error(PQerrorMessage(conn.get()));
    return r;
  }
};

class PgPolygonWriter {
  PgConnection db;
  std::vector<char> buffer;
  static void be32(std::vector<char>& b, uint32_t v) {
    for (int i = 3; i >= 0; --i) b.push_back(static_cast<char>(v >> (8*i)));
  }
  static void le32(std::vector<char>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<char>(v >> (8*i)));
  }
  static void le_double(std::vector<char>& b, double v) {
    uint64_t bits; std::memcpy(&bits, &v, sizeof(bits));
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<char>(bits >> (8*i)));
  }
  static void ring(std::vector<char>& b, const std::vector<Point>& pts) {
    if (pts.empty()) throw std::runtime_error("Empty polygon ring");
    bool closed = pts.front().x == pts.back().x && pts.front().y == pts.back().y;
    le32(b, static_cast<uint32_t>(pts.size() + !closed));
    auto point = [&](const Point& p) { le_double(b, p.y); le_double(b, p.x); };
    for (const auto& p : pts) point(p);
    if (!closed) point(pts.front());
  }
  void flush() {
    if (buffer.empty()) return;
    if (buffer.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        PQputCopyData(db.conn.get(), buffer.data(), static_cast<int>(buffer.size())) != 1)
      throw std::runtime_error(PQerrorMessage(db.conn.get()));
    buffer.clear();
  }
 public:
  PgPolygonWriter() {
    db.exec("CREATE EXTENSION IF NOT EXISTS postgis");
    db.exec("BEGIN");
    db.exec("DROP TABLE IF EXISTS public.contrek_polygons");
    db.exec("CREATE TABLE public.contrek_polygons (id bigint GENERATED ALWAYS AS IDENTITY, class_id bigint NOT NULL, geom geometry(Polygon,0) NOT NULL)");
    db.exec("COPY public.contrek_polygons (class_id,geom) FROM STDIN BINARY", PGRES_COPY_IN);
    const char header[] = "PGCOPY\n\377\r\n\0";
    buffer.insert(buffer.end(), header, header + 11);
    be32(buffer, 0); be32(buffer, 0);
  }
  void write(const std::list<Polygon>& polygons) {
    for (const auto& p : polygons) {
      buffer.push_back(0); buffer.push_back(2);
      be32(buffer, 8);
      uint64_t cls = p.class_id & 0xFFu;
      for (int i = 7; i >= 0; --i) buffer.push_back(static_cast<char>(cls >> (8*i)));
      size_t length_pos = buffer.size(); be32(buffer, 0);
      size_t start = buffer.size();
      buffer.push_back(1); le32(buffer, 3); le32(buffer, static_cast<uint32_t>(1 + p.inner.size()));
      ring(buffer, p.outer);
      for (const auto& h : p.inner) ring(buffer, h);
      size_t length = buffer.size() - start;
      if (length > static_cast<size_t>(std::numeric_limits<int>::max())) throw std::runtime_error("WKB too large");
      for (int i = 0; i < 4; ++i) buffer[length_pos+i] = static_cast<char>(length >> (8*(3-i)));
      if (buffer.size() >= 4*1024*1024) flush();
    }
  }
  void finish() {
    buffer.push_back(static_cast<char>(255)); buffer.push_back(static_cast<char>(255)); flush();
    if (PQputCopyEnd(db.conn.get(), nullptr) != 1) throw std::runtime_error(PQerrorMessage(db.conn.get()));
    bool ok = false;
    while (PGresult* raw = PQgetResult(db.conn.get())) {
      PgConnection::Result r(raw, PQclear);
      if (PQresultStatus(raw) != PGRES_COMMAND_OK) throw std::runtime_error(PQresultErrorMessage(raw));
      ok = true;
    }
    if (!ok) throw std::runtime_error("Missing COPY result");
    db.exec("COMMIT");
  }
};

PolyMetrics count_postgis(const std::string& table) {
  PgConnection db;
  auto r = db.exec("SELECT count(*), coalesce(sum(ST_NumInteriorRings(geom)),0) FROM public." + table, PGRES_TUPLES_OK);
  return {std::stoll(PQgetvalue(r.get(),0,0)), std::stoll(PQgetvalue(r.get(),0,1))};
}

ProcessResult* stream_progressive_tiff_image(const std::string& filepath, const std::string& geojson_filepath, uint32_t stripe_height, int connectivity, bool postgis) {
  ProcessResult* merged_result = nullptr;

  Options varguments = {
    //{"unsafe_mode", true},
    {"topology", Identifier{"planar"}},
    {"return_exverted_points", true},
    {"compress", Options{
      {"linear", true},
      {"uniq", true},
    }},
  };

  const bool is_tiff = filepath.size() >= 4 &&
    (filepath.substr(filepath.size() - 4) == ".tif" ||
     (filepath.size() >= 5 && filepath.substr(filepath.size() - 5) == ".tiff"));
  std::unique_ptr<RasterSource> source_ptr;
  if (is_tiff) source_ptr = std::make_unique<TiffSource>(filepath, true);
  else source_ptr = std::make_unique<PngSource>(filepath);
  RasterSource& source = *source_ptr;

  if (stripe_height >= source.height()) {
    throw std::invalid_argument("stripe_height must be smaller than image height");
  }

  RasterStreamer streamer(source, stripe_height);

  // allocates stripe buffer
  RawBitmap stripe_bitmap(source.width(), stripe_height);
  RGBNotMatcher not_matcher(-1);

  std::vector<char> buffer(4 * 1024 * 1024);
  std::ofstream shared_stream;
  std::unique_ptr<PgPolygonWriter> writer;
  std::unique_ptr<StreamingMerger> vmerger;
  if (postgis) {
    writer = std::make_unique<PgPolygonWriter>();
    vmerger = std::make_unique<CallbackStreamingMerger>(0, varguments,
      [&](const std::list<Polygon>& polygons) { writer->write(polygons); });
  } else {
    shared_stream.rdbuf()->pubsetbuf(buffer.data(), buffer.size());
    shared_stream.open(geojson_filepath, std::ios::out | std::ios::binary);
    if (!shared_stream) throw std::runtime_error("Unable creating output streaming file");
    if (is_tiff) {
      std::optional<GeoLocalization> geoloc;
      geoloc = static_cast<const TiffSource&>(source).geo_localization();
      if (geoloc.has_value()) {
        varguments["geo_localization"] = geoloc->to_options();
      }
    }
    vmerger = std::make_unique<GeoJsonStreamingMerger>(0, varguments, &shared_stream);
  }

  try {
    uint32_t processed_rows = 0;
    bool first = true;
    int stripe_count = 0;

    // main stripes loop
    streamer.each(stripe_bitmap, [&](Bitmap& bitmap, uint32_t buffer_rows, std::size_t, std::size_t) {
      // stripe contour tracing
      Options finder_options = {
        {"processing_height", static_cast<int>(buffer_rows)},
        {"versus", Identifier{"a"}},
        {"bounds", true},
        {"multiclass", true},
        {"topology", Identifier{"planar"}},
        {"return_exverted_points", true},
        {"connectivity", connectivity},
        {"compress", Options{
          {"linear", true},
          {"uniq", true},
        }},
      };

      VerticalPolygonFinder polygon_finder(&bitmap, &not_matcher, nullptr, finder_options);
      std::unique_ptr<ProcessResult> result(polygon_finder.process_info());

      if (result) {
        // Temporary: enforce raster scan order
        result->polygons.sort([](const Polygon& a, const Polygon& b) {
          if (a.bounds.min_y != b.bounds.min_y)
            return a.bounds.min_y < b.bounds.min_y;

          return a.bounds.min_x < b.bounds.min_x;
        });

        std::cout << "stripe " << stripe_count << ": found polygons " << result->groups << std::endl;

        processed_rows += buffer_rows - (first ? 0 : RasterStreamer::OVERLAP);
        vmerger->add_tile(*result, processed_rows == source.height());


      }

      stripe_count++;
      first = false;
    });

    merged_result = vmerger->process_info();
    if (writer) writer->finish();
    else { shared_stream.close(); if (!shared_stream) throw std::runtime_error("GeoJSON write failed"); }
    std::cout << "total found polygons " << merged_result->groups << std::endl;

  } catch (const std::exception& e) {
    std::cerr << "\n[ERROR] Processing exception: " << e.what() << std::endl;
    delete merged_result;
    throw;
  }

  return merged_result;
}

EngineMetrics run_contrek_isolated(const std::string& path, const std::string& name, uint32_t stripe_height, int connectivity, const std::filesystem::path& output_dir, bool postgis) {
  int fd[2];
  if (pipe(fd) != 0) throw std::runtime_error("pipe failed");

  pid_t pid = fork();
  if (pid < 0) { close(fd[0]); close(fd[1]); throw std::runtime_error("fork failed"); }
  if (pid == 0) {
    close(fd[0]);
    EngineMetrics m{};
    const std::string output_path = (output_dir / ("contrek_" + name + ".geojson")).string();
    double start = now_ms();
    auto result = stream_progressive_tiff_image(path, output_path, stripe_height, connectivity, postgis);
    m.time_ms = now_ms() - start;
    m.ram_mb = get_peak_rss();
    delete result;
    PolyMetrics res = postgis ? count_postgis("contrek_polygons") : count_polygons_and_holes_gdal(output_path);
    m.external = res.external;
    m.holes = res.holes;
    write(fd[1], &m, sizeof(m));
    close(fd[1]);
    _exit(0);
  }
  close(fd[1]);
  EngineMetrics m{};
  const auto received = read(fd[0], &m, sizeof(m));
  close(fd[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  if (received != sizeof(m) || !WIFEXITED(status) || WEXITSTATUS(status) != 0) throw std::runtime_error("Contrek child failed");
  return m;
}

EngineMetrics run_gdal_isolated_multiclass(const std::string& path, const std::string& name, int connectivity, const std::filesystem::path& output_dir, bool postgis) {
  int fd[2];
  if (pipe(fd) != 0) {
    throw std::runtime_error("pipe failed");
  }

  pid_t pid = fork();
  if (pid < 0) { close(fd[0]); close(fd[1]); throw std::runtime_error("fork failed"); }

  if (pid == 0) {
    close(fd[0]);
    EngineMetrics m{};

    const double start_time = now_ms();
    auto* src = (GDALDataset*)GDALOpen(path.c_str(), GA_ReadOnly);
    if (!src) {
      write(fd[1], &m, sizeof(m));
      close(fd[1]);
      _exit(1);
    }

    // Native single-band Byte land-cover raster: no UInt32 expansion or mask.
    // Match Contrek multiclass behavior: include class 0 as well.
    const bool is_tiff_input = path.size() >= 4 &&
        (path.substr(path.size() - 4) == ".tif" ||
         (path.size() >= 5 && path.substr(path.size() - 5) == ".tiff"));
    if (is_tiff_input && src->GetRasterCount() == 1 &&
        src->GetRasterBand(1)->GetRasterDataType() == GDT_Byte) {
      const std::string geojson = (output_dir / ("gdal_multiclass_" + name + ".geojson")).string();
      if (postgis) {
        auto* vrt_driver = GetGDALDriverManager()->GetDriverByName("VRT");
        auto* vrt = vrt_driver ? vrt_driver->CreateCopy("", src, FALSE, nullptr, nullptr, nullptr) : nullptr;
        double gt[6] = {0,1,0,0,0,1};
        if (!vrt || vrt->SetGeoTransform(gt) != CE_None) throw std::runtime_error("Cannot create pixel-grid VRT");
        CPLSetConfigOption("PG_USE_COPY", "YES");
        auto* dst = static_cast<GDALDataset*>(GDALOpenEx("PG:", GDAL_OF_VECTOR | GDAL_OF_UPDATE, nullptr, nullptr, nullptr));
        if (!dst) throw std::runtime_error("Cannot open PostgreSQL through GDAL");
        char** layer_opts = nullptr;
        layer_opts = CSLSetNameValue(layer_opts, "OVERWRITE", "YES");
        layer_opts = CSLSetNameValue(layer_opts, "SCHEMA", "public");
        layer_opts = CSLSetNameValue(layer_opts, "GEOMETRY_NAME", "geom");
        layer_opts = CSLSetNameValue(layer_opts, "FID", "id");
        layer_opts = CSLSetNameValue(layer_opts, "FID64", "YES");
        layer_opts = CSLSetNameValue(layer_opts, "SPATIAL_INDEX", "NONE");
        auto* layer = dst->CreateLayer("gdal_polygons", nullptr, wkbPolygon, layer_opts);
        CSLDestroy(layer_opts);
        if (!layer) throw std::runtime_error("Cannot create GDAL table");
        OGRFieldDefn field("class_id", OFTInteger64);
        if (layer->CreateField(&field) != OGRERR_NONE) throw std::runtime_error("Cannot create class_id");
        char** opts = nullptr;
        if (connectivity == 8) opts = CSLSetNameValue(opts, "8CONNECTED", "8");
        if (dst->StartTransaction() != OGRERR_NONE) throw std::runtime_error("Cannot start GDAL transaction");
        CPLErr err = GDALPolygonize(vrt->GetRasterBand(1), nullptr, layer, layer->GetLayerDefn()->GetFieldIndex("class_id"), opts, nullptr, nullptr);
        CSLDestroy(opts);
        if (err != CE_None || layer->SyncToDisk() != OGRERR_NONE || dst->CommitTransaction() != OGRERR_NONE) throw std::runtime_error("GDAL PostGIS write failed");
        GDALClose(dst); GDALClose(vrt); GDALClose(src);
        m.time_ms = now_ms() - start_time;
        m.ram_mb = get_peak_rss();
        auto counts = count_postgis("gdal_polygons");
        m.external = counts.external; m.holes = counts.holes;
        write(fd[1], &m, sizeof(m)); close(fd[1]); _exit(0);
      }
      std::remove(geojson.c_str());
      auto* driver = GetGDALDriverManager()->GetDriverByName("GeoJSON");
      auto* dst = driver ? driver->Create(geojson.c_str(), 0, 0, 0, GDT_Unknown, nullptr) : nullptr;
      if (!dst) {
        GDALClose(src);
        _exit(1);
      }
      OGRLayer* layer = dst->CreateLayer("gdal_contours", nullptr, wkbPolygon, nullptr);
      if (!layer) {
        GDALClose(dst);
        GDALClose(src);
        _exit(1);
      }
      OGRFieldDefn field("PixelVal", OFTInteger);
      if (layer->CreateField(&field) != OGRERR_NONE) {
        GDALClose(dst);
        GDALClose(src);
        _exit(1);
      }
      const int pix = layer->GetLayerDefn()->GetFieldIndex("PixelVal");
      char** opts = nullptr;
      if (connectivity == 8) opts = CSLSetNameValue(opts, "8CONNECTED", "8");
      CPLErr err = GDALPolygonize(src->GetRasterBand(1), nullptr,
                                  layer, pix, opts, nullptr, nullptr);
      CSLDestroy(opts);
      GDALClose(dst);
      GDALClose(src);
      m.time_ms = now_ms() - start_time;
      m.ram_mb = get_peak_rss();
      if (err != CE_None) {
        std::cerr << "[ERR] GDALPolygonize failed" << std::endl;
        _exit(1);
      }
      PolyMetrics res = count_polygons_and_holes_gdal(geojson);
      m.external = res.external;
      m.holes = res.holes;
      write(fd[1], &m, sizeof(m));
      close(fd[1]);
      _exit(0);
    }

    const int xsize = src->GetRasterXSize();
    const int ysize = src->GetRasterYSize();
    const int band_count = src->GetRasterCount();

    if (band_count < 1 || band_count > 4) {
      std::cerr << "Unsupported PNG band count: " << band_count << std::endl;
      GDALClose(src);
      _exit(1);
    }

    auto* memDriver = GetGDALDriverManager()->GetDriverByName("MEM");

    auto* colorDS = memDriver->Create("", xsize, ysize, 1, GDT_UInt32, nullptr);
    auto* maskDS  = memDriver->Create("", xsize, ysize, 1, GDT_Byte, nullptr);

    if (!colorDS || !maskDS) {
      if (colorDS) GDALClose(colorDS);
      if (maskDS) GDALClose(maskDS);
      GDALClose(src);
      _exit(1);
    }

    auto* colorBand = colorDS->GetRasterBand(1);
    auto* maskBand  = maskDS->GetRasterBand(1);

    std::vector<GByte> r(xsize), g(xsize), b(xsize), a(xsize);
    std::vector<GUInt32> colorRow(xsize);
    std::vector<GByte> maskRow(xsize);

    bool read_ok = true;

    // Convert PNG pixels to the same logical 32-bit color representation.
    for (int y = 0; y < ysize && read_ok; ++y) {
      auto readBand = [&](int index, std::vector<GByte>& buffer) {
        return src->GetRasterBand(index)->RasterIO(
          GF_Read, 0, y, xsize, 1,
          buffer.data(), xsize, 1, GDT_Byte, 0, 0
        ) == CE_None;
      };

      if (!readBand(1, r)) {
        read_ok = false;
        break;
      }

      if (band_count >= 3) {
        read_ok = readBand(2, g) && readBand(3, b);
      } else {
        g = r;
        b = r;
      }

      if (!read_ok) break;

      if (band_count == 2 || band_count == 4) {
        read_ok = readBand(band_count, a);
      } else {
        std::fill(a.begin(), a.end(), 255);
      }

      if (!read_ok) break;

      for (int x = 0; x < xsize; ++x) {
        colorRow[x] =
          (static_cast<GUInt32>(a[x]) << 24) |
          (static_cast<GUInt32>(r[x]) << 16) |
          (static_cast<GUInt32>(g[x]) << 8)  |
           static_cast<GUInt32>(b[x]);

        // Equivalent to RGBNotMatcher(-1) for opaque white pixels.
        maskRow[x] = (colorRow[x] != 0xFFFFFFFFu) ? 1 : 0;
      }

      read_ok =
        colorBand->RasterIO(
          GF_Write, 0, y, xsize, 1,
          colorRow.data(), xsize, 1, GDT_UInt32, 0, 0
        ) == CE_None &&
        maskBand->RasterIO(
          GF_Write, 0, y, xsize, 1,
          maskRow.data(), xsize, 1, GDT_Byte, 0, 0
        ) == CE_None;
    }

    GDALClose(src);

    if (!read_ok) {
      GDALClose(colorDS);
      GDALClose(maskDS);
      _exit(1);
    }

    const std::string geojson = (output_dir / ("gdal_multiclass_" + name + ".geojson")).string();
    std::remove(geojson.c_str());

    auto* driver = GetGDALDriverManager()->GetDriverByName("GeoJSON");
    auto* dst = driver->Create(geojson.c_str(), 0, 0, 0, GDT_Unknown, nullptr);

    if (!dst) {
      GDALClose(colorDS);
      GDALClose(maskDS);
      _exit(1);
    }

    auto* layer = dst->CreateLayer("gdal_contours", nullptr, wkbPolygon, nullptr);

    // UInt32 values can exceed signed 32-bit range.
    OGRFieldDefn field("PixelVal", OFTInteger64);
    layer->CreateField(&field);

    int pix = layer->GetLayerDefn()->GetFieldIndex("PixelVal");

    char** opts = nullptr;
    if (connectivity == 8) opts = CSLSetNameValue(opts, "8CONNECTED", "8");

    // Measure polygonization + GeoJSON writing, including dataset closure.
    CPLErr err = GDALPolygonize(
      colorBand,
      maskBand,
      layer,
      pix,
      opts,
      nullptr,
      nullptr
    );

    CSLDestroy(opts);
    GDALClose(dst);

    m.time_ms = now_ms() - start_time;
    m.ram_mb = get_peak_rss();

    GDALClose(colorDS);
    GDALClose(maskDS);

    if (err != CE_None) {
      std::cerr << "[ERR] GDALPolygonize failed" << std::endl;
      _exit(1);
    }

    PolyMetrics res = count_polygons_and_holes_gdal(geojson);
    m.external = res.external;
    m.holes = res.holes;

    write(fd[1], &m, sizeof(m));
    close(fd[1]);
    _exit(0);
  }

  close(fd[1]);

  EngineMetrics m{};
  const ssize_t received = read(fd[0], &m, sizeof(m));
  close(fd[0]);

  int status = 0;
  waitpid(pid, &status, 0);

  if (received != sizeof(m) ||
      !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    m.time_ms = -1;
    m.ram_mb = -1;
  }

  return m;
}

bool get_png_dimensions(const std::string& filepath, int& width, int& height) {
  std::ifstream file(filepath, std::ios::binary);
  if (!file) return false;
  file.seekg(16);
  uint32_t w_be, h_be;
  file.read(reinterpret_cast<char*>(&w_be), sizeof(w_be));
  file.read(reinterpret_cast<char*>(&h_be), sizeof(h_be));
  if (!file) return false;
  width = static_cast<int>(ntohl(w_be));
  height = static_cast<int>(ntohl(h_be));
  return true;
}


int main(int argc, char* argv[]) try {
  std::string image_path;
  std::filesystem::path output_dir = ".";
  int connectivity = 8;
  uint32_t stripe_height = 200;
  bool contrek_only = false;
  bool postgis = true;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];

    if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: " << argv[0] << " --image FILE [OPTIONS]\n"
                << "  --image FILE         Raster image in ../../images/ (required)\n"
                << "  --connectivity N     4 or 8 (default: 8)\n"
                << "  --stripe-height N    Contrek stripe height (default: 200)\n"
                << "  --output-dir DIR     Output directory (default: current directory)\n"
                << "  --postgis            Use PostGIS output (default)\n"
                << "  --geojson            Use GeoJSON output instead\n"
                << "  --contrek-only       Run Contrek only (including GeoJSON readback)\n"
                << "  --help, -h           Show this help message\n";
      return 0;
    }

    if (arg == "--image") {
      if (i + 1 >= argc || argv[i + 1][0] == '-') {
        std::cerr << "[ERROR] --image requires a filename\n";
        return 1;
      }
      image_path = argv[++i];
    } else if (arg == "--geojson") {
      postgis = false;
    } else if (arg == "--postgis") {
      postgis = true;
    } else if (arg == "--contrek-only") {
      contrek_only = true;
    } else if (arg == "--output-dir") {
      if (i + 1 >= argc || argv[i + 1][0] == '-' || argv[i + 1][0] == '\0') {
        std::cerr << "[ERROR] --output-dir requires a directory\n";
        return 1;
      }
      output_dir = argv[++i];
    } else if (arg == "--connectivity") {
      if (i + 1 >= argc) {
        std::cerr << "[ERROR] --connectivity requires a value\n";
        return 1;
      }
      try {
        const std::string value = argv[++i];
        if (value != "4" && value != "8") throw std::invalid_argument("connectivity");
        connectivity = std::stoi(value);
      } catch (const std::exception&) {
        std::cerr << "[ERROR] Connectivity must be 4 or 8\n";
        return 1;
      }
    } else if (arg == "--stripe-height") {
      if (i + 1 >= argc) {
        std::cerr << "[ERROR] --stripe-height requires a value\n";
        return 1;
      }
      try {
        const std::string value = argv[++i];
        if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
          throw std::invalid_argument("stripe-height");
        const auto parsed = std::stoull(value);
        if (parsed == 0 || parsed > std::numeric_limits<uint32_t>::max())
          throw std::out_of_range("stripe-height");
        stripe_height = static_cast<uint32_t>(parsed);
      } catch (const std::exception&) {
        std::cerr << "[ERROR] Stripe height must be a positive integer <= UINT32_MAX\n";
        return 1;
      }
    } else {
      std::cerr << "[ERROR] Unknown argument: " << arg << "\n";
      return 1;
    }
  }

  if (image_path.empty()) {
    std::cerr << "[ERROR] Missing required argument: --image\n"
              << "Usage: " << argv[0] << " --image FILE\n";
    return 1;
  }

  try {
    std::filesystem::create_directories(output_dir);
    if (!std::filesystem::is_directory(output_dir)) {
      throw std::runtime_error("not a directory");
    }
    std::string probe = (output_dir / ".benchmark-write-XXXXXX").string();
    std::vector<char> probe_name(probe.begin(), probe.end());
    probe_name.push_back('\0');
    int probe_fd = mkstemp(probe_name.data());
    if (probe_fd < 0) throw std::runtime_error("directory is not writable");
    const bool write_ok = write(probe_fd, "x", 1) == 1;
    const bool close_ok = close(probe_fd) == 0;
    const bool remove_ok = unlink(probe_name.data()) == 0;
    if (!write_ok || !close_ok || !remove_ok)
      throw std::runtime_error("output directory write test failed");
  } catch (const std::exception& e) {
    std::cerr << "[ERROR] Output directory " << output_dir << ": " << e.what() << "\n";
    return 1;
  }
  std::cout << "Output directory: " << output_dir << std::endl;

  GDALAllRegister();

  const std::string path = "../../images/" + image_path;

  auto* info_ds = static_cast<GDALDataset*>(
    GDALOpen(path.c_str(), GA_ReadOnly)
  );

  if (!info_ds) {
    std::cerr << "[ERROR] Cannot open image: " << path << "\n";
    return 1;
  }

  const int width = info_ds->GetRasterXSize();
  const int height = info_ds->GetRasterYSize();
  if (postgis && (!(path.size() >= 4 && (path.substr(path.size()-4) == ".tif" || (path.size() >= 5 && path.substr(path.size()-5) == ".tiff"))) || info_ds->GetRasterCount() != 1 || info_ds->GetRasterBand(1)->GetRasterDataType() != GDT_Byte)) {
    GDALClose(info_ds); throw std::runtime_error("PostGIS mode currently requires a single-band Byte TIFF");
  }
  GDALClose(info_ds);

  if (stripe_height >= static_cast<uint32_t>(height)) {
    std::cerr << "[ERROR] --stripe-height must be smaller than image height (" << height << ")\n";
    return 1;
  }

  std::cout << "Reading: " << path << "\n"
            << "Image dimensions: " << width << "x" << height << " px\n"
            << "Connectivity: " << connectivity << ", stripe height: " << stripe_height << "\n";

  std::cout << "=== Processing " << path << " ===\n";

  auto contrek = run_contrek_isolated(path, image_path, stripe_height, connectivity, output_dir, postgis);

  std::cout << "\n=== CONTREK RESULTS ==="
          << "\nOuter: " << contrek.external
          << "\nInner: " << contrek.holes
          << "\nTime: " << contrek.time_ms << " ms"
          << "\nRAM: " << contrek.ram_mb << " MB"
          << "\n======================="
          << std::endl;

  if (contrek_only) {
    std::cout << "Contrek-only run finished; GDAL polygonization skipped." << std::endl;
    return 0;
  }

  auto gdal = run_gdal_isolated_multiclass(path, image_path, connectivity, output_dir, postgis);

  if (gdal.time_ms < 0) throw std::runtime_error("GDAL child failed");
  std::vector<BenchResult> results;
  results.push_back({
    image_path,
    contrek.time_ms, contrek.ram_mb,
    contrek.external, contrek.holes,
    gdal.time_ms, gdal.ram_mb,
    gdal.external, gdal.holes,
    width, height
  });

  // --- REPORT HTML ---


  // --- REPORT HTML ---
  const auto report_path = output_dir / (postgis ? "cpp_postgis_benchmark_results.html" : "cpp_geojson_benchmark_results.html");
  std::ofstream html(report_path);
  if (!html) {
    std::cerr << "[ERROR] Cannot open report: " << report_path << std::endl;
    return 1;
  }

  html << "<!DOCTYPE html><html><head><meta charset='UTF-8'>"
       << "<style>"
       << "body { font-family: 'Segoe UI', sans-serif; background: #f0f2f5; padding: 30px; }"
       << "table { border-collapse: collapse; width: 100%; background: white; border-radius: 8px; overflow: hidden; box-shadow: 0 4px 15px rgba(0,0,0,0.1); }"
       << "th, td { padding: 10px 6px; text-align: center; border-bottom: 1px solid #eee; font-size: 12px; }"
       << "th { background-color: #232f3e; color: white; text-transform: uppercase; font-size: 10px; letter-spacing: 1px; text-align: center; }"
       << ".img-name { text-align: left; font-weight: bold; color: #1a73e8; font-size: 11px; }"
       << ".contrek-col { background-color: #f1f8ff; }"
       << ".gdal-col { background-color: #fcf2ff; }"
       << ".setup-cell { text-align: center; font-family: monospace; color: #666; font-weight: bold; }"
       << ".winner-label { font-weight: bold; text-align: center; font-size: 9px; padding: 2px 4px; border-radius: 4px; }"
       << ".winner-ct { background: #d4edda; color: #155724; box-shadow: 0 0 6px 3px rgba(46, 204, 113, 0.3);}"
       << ".winner-gd { background: #f8d7da; color: #721c24; }"
       << ".check { display:inline-block; color:#2ecc71; font-weight:bold; font-size:18px; text-align:center; margin-left:4px; }"
       << ".ratio-pill { padding: 4px 8px; border-radius: 12px; font-size: 11px; font-weight: bold; display: inline-block; min-width: 40px; }"
       << ".good { background: #2ecc71; color: white; }"
       << ".bad { background: #e67e22; color: white; }"
       << "</style></head><body>";

  html << "<h1 style='color: #232f3e;'>Contrek vs GDAL: Native Benchmark Report</h1>";
  html << "<p>Connectivity: " << connectivity
       << " | Output: " << (postgis ? "PostGIS" : "GeoJSON")
       << " | Contrek stripe height: " << stripe_height << " rows</p>";
  html << "<table><thead>";
  html << "<tr><th rowspan='2'>Target Image</th><th rowspan='2'>MP</th>"
       << "<th colspan='6'>CONTREK ENGINE</th>"
       << "<th colspan='6'>GDAL ENGINE (GDALPolygonize)</th>"
       << "<th colspan='2'>RATIOS</th></tr>";
  html << "<tr><th>Ext.</th><th>Hole</th><th>Time</th><th>Time Better?</th><th>RAM</th><th>Ram Better?</th>"
       << "<th>Ext.</th><th>Hole</th><th>Time</th><th>Time Better?</th><th>RAM</th><th>Ram Better?</th>"
       << "<th>Contrek Speed</th><th>Contrek RAM Usage</th></tr>";
  html << "</thead><tbody>";

  for (const auto& r : results) {
    double mp = (static_cast<double>(r.w) * r.h) / 1000000.0;
    double speed_ratio = r.c_time / r.g_time;
    double ram_ratio   = r.c_ram / r.g_ram;
    
    bool ct_speed_win = r.c_time < r.g_time;
    bool ct_ram_win   = r.c_ram < r.g_ram;

    html << "<tr>";
    html << "<td class='img-name'>" << r.name << "</td>";
    html << "<td>" << std::fixed << std::setprecision(1) << mp << "</td>";
    
    // --- CONTREK STATS ---
    html << "<td class='contrek-col'>" << r.c_external << "</td>";
    html << "<td class='contrek-col'>" << r.c_holes << "</td>";
    html << "<td class='contrek-col'>" << (int)r.c_time << "ms</td>";
    html << "<td class='contrek-col'>" << (ct_speed_win ? "<span class='winner-label winner-ct check'>\u2713</span>" : "-") << "</td>";
    html << "<td class='contrek-col'>" << (int)r.c_ram << "MB</td>";
    html << "<td class='contrek-col'>" << (ct_ram_win ? "<span class='winner-label winner-ct check'>\u2713</span>" : "-") << "</td>";

    // --- GDAL STATS ---
    html << "<td class='gdal-col'>" << r.g_external << "</td>";
    html << "<td class='gdal-col'>" << r.g_holes << "</td>";
    html << "<td class='gdal-col'>" << (int)r.g_time << "ms</td>";
    html << "<td class='gdal-col'>" << (!ct_speed_win ? "<span class='winner-label winner-gd'>\u2713</span>" : "-") << "</td>";
    html << "<td class='gdal-col'>" << (int)r.g_ram << "MB</td>";
    html << "<td class='gdal-col'>" << (!ct_ram_win ? "<span class='winner-label winner-gd'>\u2713</span>" : "-") << "</td>";

    // --- RATIOS ---
    if (r.c_time > 0 && r.g_time > 0) {
      bool contrek_faster = r.c_time < r.g_time;
      double ratio = contrek_faster
        ? r.g_time / r.c_time
        : r.c_time / r.g_time;

      html << "<td><span class='ratio-pill "
           << (contrek_faster ? "good" : "bad") << "'>"
           << std::fixed << std::setprecision(2)
           << ratio
           << (contrek_faster ? "&times; faster" : "&times; slower")
           << "</span></td>";
    } else {
      html << "<td>N/A</td>";
    }

    if (r.c_ram > 0 && r.g_ram > 0) {
      double saving = (1.0 - r.c_ram / r.g_ram) * 100.0;

      html << "<td><span class='ratio-pill "
           << (saving >= 0 ? "good" : "bad") << "'>"
           << std::fixed << std::setprecision(1)
           << std::abs(saving)
           << (saving >= 0 ? "% less RAM" : "% more RAM")
           << "</span></td>";
    } else {
      html << "<td>N/A</td>";
    }

  }

  html << "</tbody></table></body></html>";
  html.close();
  
  std::cout << "\n[OK] Benchmark done! Report data to " << report_path << std::endl;
}

catch (const std::exception& e) {
  std::cerr << "[ERROR] " << e.what() << std::endl;
  return 1;
}

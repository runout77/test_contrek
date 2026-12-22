// Contrek vs Terrio multiclass TIFF polygonization benchmark (Linux).
// Both timed processes read one Byte band, include all pixel values and write GeoJSON.
// GDAL is used only for input metadata and untimed output polygon/ring counts.
#include <iostream>
#include <vector>
#include <string>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <cstdio>
#include <fstream>
#include <cstdint>
#include <stdexcept>
#include <memory>
#include <filesystem>
#include <optional>
#include <limits>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gdal_priv.h"
#include "cpl_error.h"
#include "ogrsf_frmts.h"
#include "ContrekApi.h"
#include "polygon/finder/VerticalPolygonFinder.h"
#include "polygon/finder/concurrent/StreamingMerger.h"
#include "polygon/finder/concurrent/GeoJsonStreamingMerger.h"
#include "polygon/bitmaps/streaming/TiffSource.h"
#include "polygon/bitmaps/streaming/RasterStreamer.h"

namespace fs = std::filesystem;

void run_contrek(const std::string& path, const std::string& output,
                 uint32_t stripe_height, int connectivity) {
  // Same extraction, ordering and compression options as gdal_test_multiclass.cpp.
  Options merger_options = {
    {"compress", Options{{"linear", true}, {"uniq", true}}},
  };
  TiffSource source(path, true);
  if (stripe_height <= RasterStreamer::OVERLAP || stripe_height >= source.height())
    throw std::invalid_argument("Stripe height must exceed overlap and be less than raster height");
  RasterStreamer streamer(source, stripe_height);
  RawBitmap stripe_bitmap(source.width(), stripe_height);

  std::vector<char> buffer(4 * 1024 * 1024);
  std::ofstream stream;
  stream.rdbuf()->pubsetbuf(buffer.data(), buffer.size());
  stream.open(output, std::ios::out | std::ios::binary);
  if (!stream) throw std::runtime_error("Cannot open Contrek output");
  std::optional<GeoLocalization> geoloc = source.geo_localization();
  if (geoloc.has_value())
    merger_options["geo_localization"] = geoloc->to_options();

  GeoJsonStreamingMerger merger(0, merger_options, &stream);
  uint32_t processed_rows = 0;
  bool first = true;
  int stripe_count = 0;
  streamer.each(stripe_bitmap, [&](Bitmap& bitmap, uint32_t buffer_rows,
                                    std::size_t, std::size_t) {
    Options finder_options = {
      {"processing_height", static_cast<int>(buffer_rows)},
      {"versus", Identifier{"a"}},
      {"bounds", true},
      {"multiclass", true},
      {"topology", Identifier{"planar"}},
      {"return_exverted_points", true},
      {"connectivity", connectivity},
      {"compress", Options{{"linear", true}, {"uniq", true}}},
    };
    VerticalPolygonFinder finder(&bitmap, nullptr, nullptr, finder_options);
    std::unique_ptr<ProcessResult> tile(finder.process_info());
    if (!tile) throw std::runtime_error("Polygon finder returned no result");

    tile->polygons.sort([](const Polygon& a, const Polygon& b) {
      if (a.bounds.min_y != b.bounds.min_y)
        return a.bounds.min_y < b.bounds.min_y;
      return a.bounds.min_x < b.bounds.min_x;
    });
    std::cout << "stripe " << stripe_count << ": found polygons "
              << tile->groups << std::endl;
    processed_rows += buffer_rows - (first ? 0 : RasterStreamer::OVERLAP);
    merger.add_tile(*tile, processed_rows == source.height());
    ++stripe_count;
    first = false;
  });
  if (processed_rows != source.height()) throw std::runtime_error("Incomplete raster processing");
  std::unique_ptr<ProcessResult> result(merger.process_info());
  if (!result) throw std::runtime_error("Streaming merger returned no result");
  stream.close();
  if (!stream) throw std::runtime_error("GeoJSON write failed");
  std::cout << "total found polygons " << result->groups << std::endl;
}

struct Counts {
  uint64_t features = 0;
  uint64_t outer = 0;
  uint64_t holes = 0;
};

Counts count_geojson(const std::string& path) {
  GDALAllRegister();
  CPLSetConfigOption("OGR_GEOJSON_MAX_OBJ_SIZE", "0");
  GDALDataset* raw = static_cast<GDALDataset*>(
      GDALOpenEx(path.c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr));
  std::unique_ptr<GDALDataset, decltype(&GDALClose)> ds(raw, GDALClose);
  if (!ds) throw std::runtime_error("Cannot read GeoJSON: " + path);
  auto* layer = ds->GetLayer(0);
  if (!layer) throw std::runtime_error("Missing GeoJSON layer: " + path);
  Counts c{};
  auto add = [&](const OGRPolygon* p) {
    if (!p || p->IsEmpty()) throw std::runtime_error("Empty polygon");
    ++c.outer;
    c.holes += p->getNumInteriorRings();
  };
  layer->ResetReading();
  CPLErrorReset();
  while (auto* f = layer->GetNextFeature()) {
    std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)> feature(
        f, OGRFeature::DestroyFeature);
    ++c.features;
    auto* g = f->GetGeometryRef();
    if (!g || g->IsEmpty()) throw std::runtime_error("Missing/empty geometry");
    switch (wkbFlatten(g->getGeometryType())) {
      case wkbPolygon:
        add(static_cast<OGRPolygon*>(g));
        break;
      case wkbMultiPolygon: {
        auto* m = static_cast<OGRMultiPolygon*>(g);
        for (int i = 0; i < m->getNumGeometries(); ++i)
          add(static_cast<OGRPolygon*>(m->getGeometryRef(i)));
        break;
      }
      default:
        throw std::runtime_error("Unexpected geometry type");
    }
  }
  if (CPLGetLastErrorType() >= CE_Failure || c.features == 0)
    throw std::runtime_error("GeoJSON readback failed or empty");
  return c;
}

struct Metrics {
  std::string status = "Not run";
  double seconds = 0;
  double peak_mib = 0;
  bool success = false;
  std::optional<Counts> counts;
  std::string count_status = "Not run";
};

int wait_child(pid_t pid, int& status, struct rusage* usage) {
  pid_t r;
  do { r = wait4(pid, &status, 0, usage); } while (r < 0 && errno == EINTR);
  if (r < 0) throw std::runtime_error(std::string("wait4: ") + std::strerror(errno));
  return status;
}

std::string status_string(int status) {
  if (WIFEXITED(status))
    return WEXITSTATUS(status) == 0 ? "OK" : "Exit " + std::to_string(WEXITSTATUS(status));
  if (WIFSIGNALED(status))
    return "Signal " + std::to_string(WTERMSIG(status));
  return "Abnormal termination";
}

Metrics run_engine(const std::string& name, const std::vector<std::string>& command,
                   const fs::path& output) {
  std::vector<char*> args;
  for (const auto& s : command) args.push_back(const_cast<char*>(s.c_str()));
  args.push_back(nullptr);
  std::cout << "\n=== " << name << " ===\n";
  for (const auto& s : command) std::cout << std::quoted(s) << " ";
  std::cout << std::endl;
  std::cerr.flush();
  const auto start = std::chrono::steady_clock::now();
  const pid_t pid = fork();
  if (pid < 0) throw std::runtime_error("fork failed");
  if (pid == 0) {
    execvp(args[0], args.data());
    perror("execvp");
    _exit(127);
  }
  int status = 0;
  struct rusage usage{};
  wait_child(pid, status, &usage);
  Metrics m;
  m.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  m.peak_mib = usage.ru_maxrss / 1024.0; // Linux: ru_maxrss in KiB.
  m.status = status_string(status);
  m.success = WIFEXITED(status) && WEXITSTATUS(status) == 0;
  if (m.success && (!fs::is_regular_file(output) || fs::file_size(output) == 0)) {
    m.status = "Missing or empty output";
    m.success = false;
  }
  std::cout << name << ": " << m.status << " | " << std::fixed
            << std::setprecision(3) << m.seconds << " s | peak RSS "
            << std::setprecision(1) << m.peak_mib << " MiB" << std::endl;
  return m;
}

// The count pass runs in another process and can fail without losing benchmark metrics.
void read_counts(Metrics& m, const fs::path& path) {
  if (!m.success) { m.count_status = "Skipped (engine failed)"; return; }
  int fd[2];
  if (pipe(fd) != 0) throw std::runtime_error("pipe failed");
  std::cout << "\nCounting " << path << " (not timed)..." << std::endl;
  const pid_t pid = fork();
  if (pid < 0) { close(fd[0]); close(fd[1]); throw std::runtime_error("fork failed"); }
  if (pid == 0) {
    close(fd[0]);
    try {
      Counts counts = count_geojson(path.string());
      ssize_t n;
      do { n = write(fd[1], &counts, sizeof(counts)); } while (n < 0 && errno == EINTR);
      close(fd[1]);
      _exit(n == static_cast<ssize_t>(sizeof(counts)) ? 0 : 1);
    } catch (const std::exception& e) {
      std::cerr << "Count error: " << e.what() << std::endl;
      close(fd[1]);
      _exit(1);
    }
  }
  close(fd[1]);
  Counts counts{};
  size_t received = 0;
  while (received < sizeof(counts)) {
    auto n = read(fd[0], reinterpret_cast<char*>(&counts) + received, sizeof(counts) - received);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    received += static_cast<size_t>(n);
  }
  close(fd[0]);
  int status = 0;
  wait_child(pid, status, nullptr);
  if (received == sizeof(counts) && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    m.counts = counts;
    m.count_status = "OK";
    std::cout << "Features: " << counts.features << " | Outer: " << counts.outer
              << " | Holes: " << counts.holes << std::endl;
  } else {
    m.count_status = "Readback failed: " + status_string(status);
    std::cerr << m.count_status << std::endl;
  }
}

std::string escape_html(const std::string& s) {
  std::string result;
  for (char c : s) {
    switch (c) {
      case '&': result += "&amp;"; break;
      case '<': result += "&lt;"; break;
      case '>': result += "&gt;"; break;
      case '"': result += "&quot;"; break;
      default: result += c;
    }
  }
  return result;
}

void write_report(const fs::path& report, const fs::path& image, int width, int height,
                  unsigned stripe, int connectivity, const Metrics& c, const Metrics& t) {
  std::ofstream html(report);
  if (!html) throw std::runtime_error("Cannot create report");
  html << "<!doctype html><html lang='en'><meta charset='utf-8'>"
       << "<title>Contrek vs Terrio</title><style>"
       << "body{font:15px system-ui,sans-serif;background:#f0f2f5;padding:30px;color:#232f3e}"
       << "table{border-collapse:collapse;background:white;width:100%;max-width:1100px}"
       << "th,td{padding:12px;border:1px solid #ddd;text-align:right}th{background:#232f3e;color:white}"
       << "th:first-child,td:first-child{text-align:left}tr:nth-child(even){background:#f4f8fc}"
       << "</style><h1>Contrek vs Terrio: Multiclass polygonization</h1><p>"
       << escape_html(image.filename().string()) << " | " << width << " × " << height
       << " pixels | " << std::fixed << std::setprecision(1)
       << (static_cast<double>(width) * height / 1e6) << " MP | "
       << connectivity << "-connectivity | Contrek stripe: " << stripe
       << " rows | GeoJSON | all pixel values</p>"
       << "<table><tr><th>Metric</th><th>Contrek</th><th>Terrio</th></tr>";
  auto row = [&](const char* label, const std::string& a, const std::string& b) {
    html << "<tr><td>" << label << "</td><td>" << escape_html(a)
         << "</td><td>" << escape_html(b) << "</td></tr>";
  };
  auto number = [](double value, int precision) {
    std::ostringstream s;
    s << std::fixed << std::setprecision(precision) << value;
    return s.str();
  };
  auto metric = [&](const Metrics& m, double value, int precision) {
    return m.status == "Not run" ? std::string("—") :
      number(value, precision) + (m.success ? "" : " (failed run)");
  };
  auto count = [](const Metrics& m, uint64_t Counts::* member) {
    return m.counts ? std::to_string((*m.counts).*member) : std::string("—");
  };
  row("Status", c.status, t.status);
  row("Wall time (s)", metric(c, c.seconds, 3), metric(t, t.seconds, 3));
  row("Peak process RSS (MiB)", metric(c, c.peak_mib, 1), metric(t, t.peak_mib, 1));
  row("Count pass", c.count_status, t.count_status);
  row("Features", count(c, &Counts::features), count(t, &Counts::features));
  row("Outer polygons", count(c, &Counts::outer), count(t, &Counts::outer));
  row("Interior rings", count(c, &Counts::holes), count(t, &Counts::holes));
  html << "</table>";
  if (c.success && t.success && c.seconds > 0 && t.seconds > 0 && t.peak_mib > 0) {
    html << "<p>Speed ratio (Terrio / Contrek): <strong>" << std::setprecision(2)
         << t.seconds / c.seconds << "×</strong>"
         << " | Contrek time reduction: <strong>" << std::setprecision(1)
         << (1 - c.seconds / t.seconds) * 100 << "%</strong>"
         << " | Contrek RSS reduction: <strong>"
         << (1 - c.peak_mib / t.peak_mib) * 100 << "%</strong></p>";
  }
  if (c.counts && t.counts)
    html << "<p>Outer and interior ring counts: <strong>"
         << ((c.counts->outer == t.counts->outer && c.counts->holes == t.counts->holes)
             ? "identical" : "different") << "</strong></p>";
  html << "<p>Timing includes process startup, raster reading, polygonization and GeoJSON writing. "
       << "Output readback is excluded. Failed runs are not used in performance ratios. "
       << "Counts alone do not prove topological equivalence: run the independent topology comparator.</p></html>";
  html.close();
  if (!html) throw std::runtime_error("Report write failed");
}

uint32_t parse_stripe(const std::string& s) {
  if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos)
    throw std::invalid_argument("Invalid stripe height");
  auto n = std::stoull(s);
  if (n <= RasterStreamer::OVERLAP || n > static_cast<uint64_t>(std::numeric_limits<int>::max()))
    throw std::invalid_argument("Stripe height out of range");
  return static_cast<uint32_t>(n);
}

int main(int argc, char** argv) try {
  // Internal child: a fresh process, with no GDAL readback inside the measured section.
  if (argc == 6 && std::string(argv[1]) == "--internal-contrek") {
    const std::string conn = argv[5];
    if (conn != "4" && conn != "8") throw std::invalid_argument("Connectivity");
    run_contrek(argv[2], argv[3], parse_stripe(argv[4]), std::stoi(conn));
    return 0;
  }
  fs::path image, output_dir = ".";
  std::string terrio_bin = "terrio";
  int connectivity = 4;
  uint32_t stripe = 200;
  bool do_contrek = true, do_terrio = true, skip_count = false, terrio_only = false, contrek_only = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto value = [&]() {
      if (i + 1 == argc || std::string(argv[i+1]).empty() || argv[i+1][0] == '-')
        throw std::invalid_argument(arg + " requires a value");
      return std::string(argv[++i]);
    };
    if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: " << argv[0] << " --image FILE [OPTIONS]\n"
                << "  --connectivity 4|8    (default 4)\n"
                << "  --stripe-height N    (default 200)\n"
                << "  --output-dir DIR     (default .; must not contain existing outputs)\n"
                << "  --terrio-bin PATH    (default terrio from PATH)\n"
                << "  --contrek-only | --terrio-only\n"
                << "  --skip-count         Do not read back the GeoJSON files\n";
      return 0;
    } else if (arg == "--image") image = value();
    else if (arg == "--output-dir") output_dir = value();
    else if (arg == "--terrio-bin") terrio_bin = value();
    else if (arg == "--stripe-height") stripe = parse_stripe(value());
    else if (arg == "--connectivity") {
      const auto v = value();
      if (v != "4" && v != "8") throw std::invalid_argument("Connectivity must be 4 or 8");
      connectivity = std::stoi(v);
    } else if (arg == "--contrek-only") contrek_only = true;
    else if (arg == "--terrio-only") terrio_only = true;
    else if (arg == "--skip-count") skip_count = true;
    else throw std::invalid_argument("Unknown argument: " + arg);
  }
  if (contrek_only && terrio_only) throw std::invalid_argument("Choose only one engine");
  do_terrio = !contrek_only;
  do_contrek = !terrio_only;
  if (image.empty()) throw std::invalid_argument("--image FILE is required");
  if (!fs::is_regular_file(image) && !image.is_absolute()) image = fs::path("../../images") / image;
  if (!fs::is_regular_file(image)) throw std::runtime_error("Raster not found: " + image.string());
  image = fs::absolute(image);
  output_dir = fs::absolute(output_dir);
  fs::create_directories(output_dir);

  GDALAllRegister();
  std::unique_ptr<GDALDataset, decltype(&GDALClose)> ds(
      static_cast<GDALDataset*>(GDALOpen(image.c_str(), GA_ReadOnly)), GDALClose);
  if (!ds || std::string(ds->GetDriver()->GetDescription()) != "GTiff" ||
      ds->GetRasterCount() != 1 || ds->GetRasterBand(1)->GetRasterDataType() != GDT_Byte)
    throw std::runtime_error("Requires single-band Byte TIFF/GeoTIFF");
  const int width = ds->GetRasterXSize(), height = ds->GetRasterYSize();
  ds.reset();
  if (do_contrek && stripe >= static_cast<uint32_t>(height))
    throw std::invalid_argument("Stripe height must be smaller than raster height");
  const auto base = image.filename().string();
  const auto cfile = output_dir / ("contrek_" + base + ".geojson");
  const auto tfile = output_dir / ("terrio_" + base + ".geojson");
  const auto report = output_dir / "cpp_terrio_benchmark_results.html";
  // Never reuse a previous result by accident or overwrite input/output.
  //if ((do_contrek && fs::exists(cfile)) || (do_terrio && fs::exists(tfile)) || fs::exists(report))
  //  throw std::runtime_error("Existing output/report; choose a fresh --output-dir");

  Metrics c, t;
  std::cout << "Image: " << image << "\nDimensions: " << width << "x" << height
            << "\nConnectivity: " << connectivity << " | Stripe height: " << stripe << std::endl;
  const double grid_gib = (4.0 * (width + 2.0) * (height + 2.0)
                           + (width + 1.0) * (height + 1.0)) / (1024.0*1024*1024);
  if (do_terrio)
    std::cout << "Terrio label/edge grid estimate (inspected implementation): "
              << std::fixed << std::setprecision(2) << grid_gib
              << " GiB, excluding raster, runs, geometries and writer." << std::endl;
  write_report(report, image, width, height, stripe, connectivity, c, t);

  if (do_contrek) {
    c = run_engine("Contrek", {"/proc/self/exe", "--internal-contrek",
       image.string(), cfile.string(), std::to_string(stripe), std::to_string(connectivity)}, cfile);
    write_report(report, image, width, height, stripe, connectivity, c, t);
    if (!c.success && do_terrio) {
      std::cerr << "Contrek failed; skipping Terrio." << std::endl;
      return 1;
    }
  }
  if (do_terrio) {
    std::vector<std::string> command = {terrio_bin, "polygonize", image.string(), tfile.string(),
      "--band", "1", "--nomask", "--field", "PixelVal", "--format", "GeoJSON"};
    if (connectivity == 8) command.push_back("--8");
    t = run_engine("Terrio", command, tfile);
    write_report(report, image, width, height, stripe, connectivity, c, t);
  }
  if (skip_count) {
    if (do_contrek) c.count_status = "Skipped by request";
    if (do_terrio) t.count_status = "Skipped by request";
  } else {
    if (do_contrek) {
      read_counts(c, cfile);
      write_report(report, image, width, height, stripe, connectivity, c, t);
    }
    if (do_terrio) read_counts(t, tfile);
  }
  write_report(report, image, width, height, stripe, connectivity, c, t);
  std::cout << "\nReport: " << report << std::endl;
  if ((do_contrek && (!c.success || (!skip_count && !c.counts))) ||
      (do_terrio && (!t.success || (!skip_count && !t.counts)))) return 1;
  if (c.counts && t.counts &&
      (c.counts->outer != t.counts->outer || c.counts->holes != t.counts->holes)) {
    std::cerr << "Polygon/ring counts differ; inspect the topology comparison." << std::endl;
    return 2;
  }
  return 0;
} catch (const std::exception& e) {
  std::cerr << "[ERROR] " << e.what() << std::endl;
  return 1;
}

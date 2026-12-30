#include "sm_platform.h"
#include "sm_thread.h"

#include <pthread.h>
#include <sys/time.h>

#include "sm_ampr_updater.h"
#include "sm_config_mount.h"
#include "sm_game_lifecycle.h"
#include "sm_log.h"
#include "sm_runtime.h"
#include "sm_shellcore_service.h"

#define AMPR_FILE_NAME "libSceAmpr.sprx"
#define AMPR_TEMP_FILE_NAME ".libSceAmpr.sprx.download"
#define AMPR_INITIAL_CHECK_DELAY_SECONDS 30u
#define AMPR_UPDATE_INTERVAL_SECONDS (4u * 60u * 60u)
#define AMPR_BUSY_RETRY_SECONDS (10u * 60u)
#define AMPR_NET_POOL_SIZE (32u * 1024u)
#define AMPR_PRIVATE_CA_COUNT 4u
#define AMPR_SSL_POOL_SIZE                                                \
  ((256u + 4u * AMPR_PRIVATE_CA_COUNT) * 1024u)
#define AMPR_HTTP_POOL_SIZE (256u * 1024u)
#define AMPR_HTTP_HEADER_MAX_SIZE (32u * 1024u)
#define AMPR_IO_BUFFER_SIZE (64u * 1024u)
#define AMPR_MAX_DOWNLOAD_SIZE (16u * 1024u * 1024u)
#define AMPR_HTTP_TIMEOUT_US (30u * 1000u * 1000u)
#define AMPR_HTTP_VERSION_1_1 2

int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
int sceNetPoolDestroy(int pool_id);
int sceSslInit(size_t pool_size);
int sceSslTerm(int ssl_id);
typedef struct {
  char *ptr;
  size_t size;
} SceSslData;
int sceSslLoadCert(int ssl_id, int ca_count, const SceSslData **ca_list,
                   const SceSslData *cert, const SceSslData *private_key);
int sceSslUnloadCert(int ssl_id);
int sceHttpInit(int net_pool_id, int ssl_id, size_t pool_size);
int sceHttpTerm(int http_id);
int sceHttpCreateTemplate(int http_id, const char *user_agent,
                           int http_version, int auto_proxy_config);
int sceHttpDeleteTemplate(int template_id);
int sceHttpCreateConnectionWithURL(int template_id, const char *url,
                                     int enable_keepalive);
int sceHttpDeleteConnection(int connection_id);
int sceHttpCreateRequestWithURL2(int connection_id, const char *method,
                                 const char *url, uint64_t content_length);
int sceHttpDeleteRequest(int request_id);
int sceHttpSendRequest(int request_id, const void *data, size_t size);
int sceHttpGetStatusCode(int request_id, int *status_code);
int sceHttpGetAllResponseHeaders(int request_id, char **headers,
                                  size_t *headers_size);
int sceHttpReadData(int request_id, void *buffer, size_t size);
int sceHttpAbortRequest(int request_id);
int sceHttpSetAutoRedirect(int id, int enabled);
int sceHttpSetResponseHeaderMaxSize(int id, size_t size);
int sceHttpSetResolveTimeOut(int id, uint32_t timeout_us);
int sceHttpSetConnectTimeOut(int id, uint32_t timeout_us);
int sceHttpSetSendTimeOut(int id, uint32_t timeout_us);
int sceHttpSetRecvTimeOut(int id, uint32_t timeout_us);

#include "sm_ampr_ca.inc"

typedef struct {
  bool enabled;
  uint64_t generation;
  char url[MAX_PATH];
  char emulators_path[MAX_PATH];
  char expected_sha256[MAX_AMPR_SHA256];
} ampr_update_config_t;

typedef enum {
  AMPR_UPDATE_FAILED = 0,
  AMPR_UPDATE_UNCHANGED,
  AMPR_UPDATE_REPLACED,
  AMPR_UPDATE_CANCELLED,
} ampr_update_result_t;

typedef struct {
  pthread_t thread;
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  bool started;
  bool stop_requested;
  bool wake_requested;
  bool net_initialized;
  uint64_t config_generation;
  int active_request_id;
} ampr_updater_state_t;

static ampr_updater_state_t g_ampr_updater = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
    .active_request_id = -1,
};

static void log_sce_failure(const char *operation, int error) {
  log_debug("  [AMPR] %s failed: 0x%08x", operation, (unsigned int)error);
}

static bool ampr_update_busy(void) {
  return runtime_sleep_mode_active() || sm_game_lifecycle_has_active_game() ||
         sm_shellcore_service_has_prepared_mount();
}

static void snapshot_update_config(ampr_update_config_t *snapshot) {
  snapshot->enabled = sm_config_ampr_settings(snapshot->url,
                                               snapshot->emulators_path);
  (void)sm_config_ampr_sha256(snapshot->expected_sha256);
  snapshot->generation = g_ampr_updater.config_generation;
}

static bool
update_snapshot_is_current_locked(const ampr_update_config_t *snapshot) {
  ampr_update_config_t current;
  snapshot_update_config(&current);
  return !g_ampr_updater.stop_requested && !runtime_sleep_mode_active() &&
         snapshot->generation == current.generation && current.enabled &&
         strcmp(snapshot->url, current.url) == 0 &&
         strcmp(snapshot->emulators_path, current.emulators_path) == 0 &&
         strcmp(snapshot->expected_sha256, current.expected_sha256) == 0;
}

static bool update_snapshot_is_current(const ampr_update_config_t *snapshot) {
  pthread_mutex_lock(&g_ampr_updater.mutex);
  bool current = update_snapshot_is_current_locked(snapshot);
  pthread_mutex_unlock(&g_ampr_updater.mutex);
  return current;
}

static bool wait_for_update_event_locked(uint32_t seconds,
                                         bool wake_early) {
  struct timespec deadline;
  if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
    log_debug("  [AMPR] cannot create update deadline: %s", strerror(errno));
    return false;
  }
  deadline.tv_sec += (time_t)seconds;

  bool wait_failed = false;
  while (!g_ampr_updater.stop_requested) {
    if (runtime_sleep_mode_active())
      break;
    if (wake_early && g_ampr_updater.wake_requested)
      break;
    g_ampr_updater.wake_requested = false;
    int rc = pthread_cond_timedwait(&g_ampr_updater.cond,
                                    &g_ampr_updater.mutex, &deadline);
    if (rc == ETIMEDOUT)
      break;
    if (rc != 0) {
      log_debug("  [AMPR] update wait failed: %s", strerror(rc));
      wait_failed = true;
      break;
    }
  }

  bool keep_running = !g_ampr_updater.stop_requested;
  g_ampr_updater.wake_requested = false;
  return keep_running && !wait_failed;
}

static bool publish_active_request(int request_id,
                                   const ampr_update_config_t *snapshot) {
  pthread_mutex_lock(&g_ampr_updater.mutex);
  bool current = update_snapshot_is_current_locked(snapshot);
  if (current)
    g_ampr_updater.active_request_id = request_id;
  pthread_mutex_unlock(&g_ampr_updater.mutex);
  return current;
}

static void clear_active_request(int request_id) {
  pthread_mutex_lock(&g_ampr_updater.mutex);
  if (g_ampr_updater.active_request_id == request_id)
    g_ampr_updater.active_request_id = -1;
  pthread_mutex_unlock(&g_ampr_updater.mutex);
}

// Keep the ID pinned until abort completes: the worker clears it before delete.
// Call with g_ampr_updater.mutex held to exclude delete and ID reuse.
static void abort_active_request_locked(void) {
  int request_id = g_ampr_updater.active_request_id;
  if (request_id < 0)
    return;
  g_ampr_updater.active_request_id = -1;
  (void)sceHttpAbortRequest(request_id);
}

static bool ensure_net_initialized(void) {
  if (g_ampr_updater.net_initialized)
    return true;

  int rc = sceNetInit();
  if (rc != 0) {
    log_sce_failure("sceNetInit", rc);
    return false;
  }
  g_ampr_updater.net_initialized = true;
  return true;
}

static bool ensure_emulators_directory(const char *path) {
  struct stat st;
  if (stat(path, &st) == 0) {
    if (S_ISDIR(st.st_mode))
      return true;
    errno = ENOTDIR;
    return false;
  }
  if (errno != ENOENT)
    return false;
  if (mkdir(path, 0755) == 0)
    return true;
  if (errno != EEXIST || stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
    return false;
  return true;
}

// Private root CA bundle (sm_ampr_ca.inc). Update and rebuild when GitHub or
// its CDN rotates issuing root certificates.
static bool load_ampr_ca_certificates(int ssl_id) {
  SceSslData certificates[AMPR_PRIVATE_CA_COUNT] = {
      {
          .ptr = g_ampr_ca_sectigo_e46_usertrust,
          .size = sizeof(g_ampr_ca_sectigo_e46_usertrust) - 1u,
      },
      {
          .ptr = g_ampr_ca_isrg_root_yr_by_x1,
          .size = sizeof(g_ampr_ca_isrg_root_yr_by_x1) - 1u,
      },
      {
          .ptr = g_ampr_ca_usertrust_ecc,
          .size = sizeof(g_ampr_ca_usertrust_ecc) - 1u,
      },
      {
          .ptr = g_ampr_ca_isrg_root_x1,
          .size = sizeof(g_ampr_ca_isrg_root_x1) - 1u,
      },
  };
  const SceSslData *ca_list[AMPR_PRIVATE_CA_COUNT];
  for (unsigned i = 0; i < AMPR_PRIVATE_CA_COUNT; ++i)
    ca_list[i] = &certificates[i];
  int rc = sceSslLoadCert(ssl_id, (int)AMPR_PRIVATE_CA_COUNT, ca_list, NULL,
                          NULL);
  if (rc != 0) {
    log_sce_failure("sceSslLoadCert", rc);
    return false;
  }
  return true;
}

static bool write_all(int fd, const void *data, size_t size) {
  const unsigned char *cursor = data;
  while (size > 0) {
    ssize_t written = write(fd, cursor, size);
    if (written < 0 && errno == EINTR)
      continue;
    if (written <= 0)
      return false;
    cursor += (size_t)written;
    size -= (size_t)written;
  }
  return true;
}

static bool downloaded_file_is_sprx(const char *path) {
  static const unsigned char self_magic[4] = {0x4f, 0x15, 0x3d, 0x1d};
  static const unsigned char elf_magic[4] = {0x7f, 'E', 'L', 'F'};
  unsigned char magic[sizeof(self_magic)];

  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return false;
  ssize_t length;
  do {
    length = read(fd, magic, sizeof(magic));
  } while (length < 0 && errno == EINTR);
  (void)close(fd);
  return length == (ssize_t)sizeof(magic) &&
         (memcmp(magic, self_magic, sizeof(magic)) == 0 ||
          memcmp(magic, elf_magic, sizeof(magic)) == 0);
}

static uint32_t sha256_rotr(uint32_t x, uint32_t n) {
  return (x >> n) | (x << (32u - n));
}

typedef struct {
  uint32_t state[8];
  uint64_t bitlen;
  uint8_t buf[64];
  size_t buflen;
} sm_sha256_t;

static void sha256_transform(sm_sha256_t *ctx, const uint8_t block[64]) {
  static const uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
      0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
      0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
      0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
      0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
      0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
      0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
  };
  uint32_t w[64];
  for (unsigned i = 0; i < 16u; ++i) {
    w[i] = ((uint32_t)block[i * 4u] << 24) |
           ((uint32_t)block[i * 4u + 1u] << 16) |
           ((uint32_t)block[i * 4u + 2u] << 8) |
           (uint32_t)block[i * 4u + 3u];
  }
  for (unsigned i = 16u; i < 64u; ++i) {
    uint32_t s0 = sha256_rotr(w[i - 15u], 7u) ^ sha256_rotr(w[i - 15u], 18u) ^
                  (w[i - 15u] >> 3u);
    uint32_t s1 = sha256_rotr(w[i - 2u], 17u) ^ sha256_rotr(w[i - 2u], 19u) ^
                  (w[i - 2u] >> 10u);
    w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
  }
  uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2],
           d = ctx->state[3], e = ctx->state[4], f = ctx->state[5],
           g = ctx->state[6], h = ctx->state[7];
  for (unsigned i = 0; i < 64u; ++i) {
    uint32_t S1 = sha256_rotr(e, 6u) ^ sha256_rotr(e, 11u) ^
                  sha256_rotr(e, 25u);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = h + S1 + ch + k[i] + w[i];
    uint32_t S0 = sha256_rotr(a, 2u) ^ sha256_rotr(a, 13u) ^
                  sha256_rotr(a, 22u);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c;
  ctx->state[3] += d; ctx->state[4] += e; ctx->state[5] += f;
  ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_update(sm_sha256_t *ctx, const uint8_t *data, size_t len) {
  ctx->bitlen += (uint64_t)len * 8u;
  while (len > 0) {
    size_t take = 64u - ctx->buflen;
    if (take > len)
      take = len;
    memcpy(ctx->buf + ctx->buflen, data, take);
    ctx->buflen += take;
    data += take;
    len -= take;
    if (ctx->buflen == 64u) {
      sha256_transform(ctx, ctx->buf);
      ctx->buflen = 0;
    }
  }
}

static bool sha256_file_hex(const char *path, char hex_out[MAX_AMPR_SHA256]) {
  static const char digits[] = "0123456789abcdef";
  sm_sha256_t ctx = {
      .state = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u},
  };
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return false;
  uint8_t *buf = malloc(AMPR_IO_BUFFER_SIZE);
  if (!buf) {
    (void)close(fd);
    return false;
  }
  bool ok = true;
  for (;;) {
    ssize_t n;
    do {
      n = read(fd, buf, AMPR_IO_BUFFER_SIZE);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
      ok = false;
      break;
    }
    if (n == 0)
      break;
    sha256_update(&ctx, buf, (size_t)n);
  }
  free(buf);
  (void)close(fd);
  if (!ok)
    return false;

  uint64_t bitlen = ctx.bitlen;
  uint8_t pad = 0x80u;
  sha256_update(&ctx, &pad, 1u);
  uint8_t zero = 0u;
  while (ctx.buflen != 56u)
    sha256_update(&ctx, &zero, 1u);
  uint8_t len_bytes[8];
  for (unsigned i = 0; i < 8u; ++i)
    len_bytes[i] = (uint8_t)(bitlen >> (56u - i * 8u));
  memcpy(ctx.buf + 56u, len_bytes, 8u);
  sha256_transform(&ctx, ctx.buf);

  for (unsigned i = 0; i < 8u; ++i) {
    uint8_t b[4] = {
        (uint8_t)(ctx.state[i] >> 24), (uint8_t)(ctx.state[i] >> 16),
        (uint8_t)(ctx.state[i] >> 8), (uint8_t)ctx.state[i],
    };
    for (unsigned j = 0; j < 4u; ++j) {
      hex_out[i * 8u + j * 2u] = digits[(b[j] >> 4) & 0x0fu];
      hex_out[i * 8u + j * 2u + 1u] = digits[b[j] & 0x0fu];
    }
  }
  hex_out[64] = '\0';
  return true;
}

static bool hex_digest_equals(const char *a, const char *b) {
  if (strlen(a) != 64u || strlen(b) != 64u)
    return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < 64u; ++i)
    diff |= (unsigned char)(a[i] ^ b[i]);
  return diff == 0;
}

static bool find_http_header(const char *headers, size_t headers_size,
                             const char *name, char *value,
                             size_t value_size) {
  if (!headers || !name || !value || value_size == 0)
    return false;

  size_t name_size = strlen(name);
  size_t offset = 0;
  while (offset < headers_size) {
    size_t line_end = offset;
    while (line_end < headers_size && headers[line_end] != '\0' &&
           headers[line_end] != '\r' && headers[line_end] != '\n') {
      line_end++;
    }

    size_t colon = offset;
    while (colon < line_end && headers[colon] != ':')
      colon++;
    if (colon - offset == name_size && colon < line_end &&
        strncasecmp(headers + offset, name, name_size) == 0) {
      size_t begin = colon + 1u;
      while (begin < line_end &&
             (headers[begin] == ' ' || headers[begin] == '\t')) {
        begin++;
      }
      size_t length = line_end - begin;
      while (length > 0 &&
             (headers[begin + length - 1u] == ' ' ||
              headers[begin + length - 1u] == '\t')) {
        length--;
      }
      if (length == 0 || length >= value_size)
        return false;
      memcpy(value, headers + begin, length);
      value[length] = '\0';
      return true;
    }

    if (line_end < headers_size && headers[line_end] == '\0')
      break;
    offset = line_end;
    while (offset < headers_size &&
           (headers[offset] == '\r' || headers[offset] == '\n')) {
      offset++;
    }
  }
  return false;
}

static bool is_leap_year(unsigned year) {
  return year % 4u == 0 && (year % 100u != 0 || year % 400u == 0);
}

static int month_number(const char *name) {
  static const char *const months[] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
  };
  for (int i = 0; i < 12; ++i) {
    if (strcasecmp(name, months[i]) == 0)
      return i + 1;
  }
  return 0;
}

static int64_t days_from_civil(int year, unsigned month, unsigned day) {
  year -= month <= 2u;
  int era = (year >= 0 ? year : year - 399) / 400;
  unsigned year_of_era = (unsigned)(year - era * 400);
  unsigned adjusted_month =
      (unsigned)((int)month + (month > 2u ? -3 : 9));
  unsigned day_of_year =
      (153u * adjusted_month + 2u) / 5u + day - 1u;
  unsigned day_of_era = year_of_era * 365u + year_of_era / 4u -
                        year_of_era / 100u + day_of_year;
  return (int64_t)era * 146097ll + (int64_t)day_of_era - 719468ll;
}

static bool parse_http_modified_time(const char *value, time_t *time_out) {
  if (!value || !time_out)
    return false;

  char weekday[5] = {0};
  char month_name[4] = {0};
  char zone[4] = {0};
  char extra;
  unsigned day = 0;
  unsigned year = 0;
  unsigned hour = 0;
  unsigned minute = 0;
  unsigned second = 0;
  int fields = sscanf(value, "%4s %u %3s %u %u:%u:%u %3s %c", weekday,
                      &day, month_name, &year, &hour, &minute, &second, zone,
                      &extra);
  int month = month_number(month_name);
  static const unsigned days_per_month[] = {31u, 28u, 31u, 30u, 31u, 30u,
                                             31u, 31u, 30u, 31u, 30u, 31u};
  if (fields != 8 || strlen(weekday) != 4u || weekday[3] != ',' ||
      strcmp(zone, "GMT") != 0 || year < 1970u || year > 9999u ||
      month == 0 || hour > 23u || minute > 59u || second > 59u) {
    return false;
  }

  unsigned max_day = days_per_month[month - 1];
  if (month == 2 && is_leap_year(year))
    max_day++;
  if (day == 0 || day > max_day)
    return false;

  int64_t timestamp =
      days_from_civil((int)year, (unsigned)month, day) * 86400ll +
      (int64_t)hour * 3600ll + (int64_t)minute * 60ll + (int64_t)second;
  time_t converted = (time_t)timestamp;
  if ((int64_t)converted != timestamp)
    return false;
  *time_out = converted;
  return true;
}

static bool try_read_remote_modified_time(int request_id, time_t *time_out) {
  char *headers = NULL;
  size_t headers_size = 0;
  int rc =
      sceHttpGetAllResponseHeaders(request_id, &headers, &headers_size);
  if (rc != 0) {
    log_sce_failure("sceHttpGetAllResponseHeaders", rc);
    return false;
  }

  char value[64];
  return find_http_header(headers, headers_size, "Last-Modified", value,
                          sizeof(value)) &&
         parse_http_modified_time(value, time_out);
}

static bool inspect_local_emulator(const char *path, bool *missing_out,
                                   time_t *modified_time_out) {
  *missing_out = false;
  *modified_time_out = 0;
  struct stat st;
  if (lstat(path, &st) != 0) {
    if (errno == ENOENT) {
      *missing_out = true;
      return true;
    }
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    errno = EINVAL;
    return false;
  }
  *modified_time_out = st.st_mtime;
  return true;
}

static bool set_file_modified_time(const char *path, time_t modified_time) {
  struct timeval times[2] = {
      {.tv_sec = modified_time, .tv_usec = 0},
      {.tv_sec = modified_time, .tv_usec = 0},
  };
  return utimes(path, times) == 0;
}

static bool regular_files_equal(const char *first, const char *second,
                                bool *equal_out) {
  *equal_out = false;

  struct stat first_st;
  if (lstat(first, &first_st) != 0) {
    if (errno == ENOENT)
      return true;
    return false;
  }
  if (!S_ISREG(first_st.st_mode)) {
    errno = EINVAL;
    return false;
  }

  struct stat second_st;
  if (lstat(second, &second_st) != 0)
    return false;
  if (!S_ISREG(second_st.st_mode)) {
    errno = EINVAL;
    return false;
  }
  if (first_st.st_size != second_st.st_size)
    return true;

  int first_fd = open(first, O_RDONLY);
  if (first_fd < 0)
    return false;
  int second_fd = open(second, O_RDONLY);
  if (second_fd < 0) {
    int saved_errno = errno;
    (void)close(first_fd);
    errno = saved_errno;
    return false;
  }

  unsigned char *buffers = malloc(AMPR_IO_BUFFER_SIZE * 2u);
  if (!buffers) {
    (void)close(second_fd);
    (void)close(first_fd);
    errno = ENOMEM;
    return false;
  }

  bool io_ok = true;
  bool equal = true;
  while (io_ok && equal) {
    ssize_t first_size;
    do {
      first_size = read(first_fd, buffers, AMPR_IO_BUFFER_SIZE);
    } while (first_size < 0 && errno == EINTR);
    if (first_size < 0) {
      io_ok = false;
      break;
    }

    size_t received = 0;
    while (received < (size_t)first_size) {
      ssize_t second_size =
          read(second_fd, buffers + AMPR_IO_BUFFER_SIZE + received,
               (size_t)first_size - received);
      if (second_size < 0 && errno == EINTR)
        continue;
      if (second_size <= 0) {
        if (second_size == 0)
          errno = EIO;
        io_ok = false;
        break;
      }
      received += (size_t)second_size;
    }
    if (!io_ok ||
        memcmp(buffers, buffers + AMPR_IO_BUFFER_SIZE,
               (size_t)first_size) != 0) {
      equal = false;
      break;
    }
    if (first_size == 0)
      break;
  }

  int saved_errno = io_ok ? 0 : errno;
  free(buffers);
  (void)close(second_fd);
  (void)close(first_fd);
  if (!io_ok)
    errno = saved_errno;
  *equal_out = equal;
  return io_ok;
}

static bool configure_http_template(int template_id) {
  int rc = sceHttpSetAutoRedirect(template_id, 1);
  if (rc != 0) {
    log_sce_failure("sceHttpSetAutoRedirect", rc);
    return false;
  }

  // GitHub redirect responses include large CSP and signed Location headers.
  rc = sceHttpSetResponseHeaderMaxSize(template_id, AMPR_HTTP_HEADER_MAX_SIZE);
  if (rc != 0) {
    log_sce_failure("sceHttpSetResponseHeaderMaxSize", rc);
    return false;
  }

  int timeout_error = 0;
  rc = sceHttpSetResolveTimeOut(template_id, AMPR_HTTP_TIMEOUT_US);
  if (timeout_error == 0 && rc != 0)
    timeout_error = rc;
  rc = sceHttpSetConnectTimeOut(template_id, AMPR_HTTP_TIMEOUT_US);
  if (timeout_error == 0 && rc != 0)
    timeout_error = rc;
  rc = sceHttpSetSendTimeOut(template_id, AMPR_HTTP_TIMEOUT_US);
  if (timeout_error == 0 && rc != 0)
    timeout_error = rc;
  rc = sceHttpSetRecvTimeOut(template_id, AMPR_HTTP_TIMEOUT_US);
  if (timeout_error == 0 && rc != 0)
    timeout_error = rc;
  if (timeout_error != 0) {
    log_sce_failure("HTTP timeout configuration", timeout_error);
    return false;
  }
  return true;
}

static bool create_and_send_request(
    int connection_id, const char *method, const ampr_update_config_t *snapshot,
    int *request_id_out, int *status_code_out,
    ampr_update_result_t *result_out) {
  int request_id = sceHttpCreateRequestWithURL2(connection_id, method,
                                                snapshot->url, 0);
  if (request_id < 0) {
    log_sce_failure("sceHttpCreateRequestWithURL2", request_id);
    return false;
  }
  *request_id_out = request_id;

  if (!publish_active_request(request_id, snapshot)) {
    *result_out = AMPR_UPDATE_CANCELLED;
    return false;
  }

  int rc = sceHttpSendRequest(request_id, NULL, 0);
  if (rc != 0) {
    if (update_snapshot_is_current(snapshot))
      log_sce_failure("sceHttpSendRequest", rc);
    else
      *result_out = AMPR_UPDATE_CANCELLED;
    return false;
  }

  rc = sceHttpGetStatusCode(request_id, status_code_out);
  if (rc != 0) {
    if (update_snapshot_is_current(snapshot))
      log_sce_failure("sceHttpGetStatusCode", rc);
    else
      *result_out = AMPR_UPDATE_CANCELLED;
    return false;
  }
  return true;
}

static ampr_update_result_t
check_and_update_ampr(const ampr_update_config_t *snapshot) {
  int net_pool_id = -1;
  int ssl_id = -1;
  int http_id = -1;
  int template_id = -1;
  int connection_id = -1;
  int request_id = -1;
  int output_fd = -1;
  unsigned char *buffer = NULL;
  bool temp_exists = false;
  bool ca_certificates_loaded = false;
  bool destination_missing = false;
  time_t local_modified_time = 0;
  time_t remote_modified_time = 0;
  ampr_update_result_t result = AMPR_UPDATE_FAILED;
  char destination[MAX_PATH];
  char temp_path[MAX_PATH];

  int written = snprintf(destination, sizeof(destination), "%s/%s",
                         snapshot->emulators_path, AMPR_FILE_NAME);
  int temp_written = snprintf(temp_path, sizeof(temp_path), "%s/%s",
                              snapshot->emulators_path, AMPR_TEMP_FILE_NAME);
  if (written <= 0 || (size_t)written >= sizeof(destination) ||
      temp_written <= 0 || (size_t)temp_written >= sizeof(temp_path)) {
    log_debug("  [AMPR] emulator destination path is too long: %s",
              snapshot->emulators_path);
    return AMPR_UPDATE_FAILED;
  }

  if (strncasecmp(snapshot->url, "https://", 8u) != 0) {
    log_debug("  [AMPR] refusing non-HTTPS update URL: %s", snapshot->url);
    return AMPR_UPDATE_FAILED;
  }

  if (!inspect_local_emulator(destination, &destination_missing,
                              &local_modified_time)) {
    log_debug("  [AMPR] cannot inspect %s: %s", destination,
              strerror(errno));
    return AMPR_UPDATE_FAILED;
  }

  if (!ensure_net_initialized())
    return AMPR_UPDATE_FAILED;

  net_pool_id = sceNetPoolCreate("sm_ampr", AMPR_NET_POOL_SIZE, 0);
  if (net_pool_id < 0) {
    log_sce_failure("sceNetPoolCreate", net_pool_id);
    goto cleanup;
  }
  ssl_id = sceSslInit(AMPR_SSL_POOL_SIZE);
  if (ssl_id < 0) {
    log_sce_failure("sceSslInit", ssl_id);
    goto cleanup;
  }
  if (strncasecmp(snapshot->url, "https://", 8u) == 0) {
    if (!load_ampr_ca_certificates(ssl_id))
      goto cleanup;
    ca_certificates_loaded = true;
  }
  // Blocking HTTP/1.1 avoids libhttp2's internal event-thread affinity.
  http_id = sceHttpInit(net_pool_id, ssl_id, AMPR_HTTP_POOL_SIZE);
  if (http_id < 0) {
    log_sce_failure("sceHttpInit", http_id);
    goto cleanup;
  }
  template_id = sceHttpCreateTemplate(http_id, "ShadowMountPlus/1.0",
                                       AMPR_HTTP_VERSION_1_1, 1);
  if (template_id < 0) {
    log_sce_failure("sceHttpCreateTemplate", template_id);
    goto cleanup;
  }
  if (!configure_http_template(template_id))
    goto cleanup;
  connection_id = sceHttpCreateConnectionWithURL(template_id, snapshot->url, 1);
  if (connection_id < 0) {
    log_sce_failure("sceHttpCreateConnectionWithURL", connection_id);
    goto cleanup;
  }

  int status_code = 0;
  if (!destination_missing) {
    if (!create_and_send_request(connection_id, "HEAD", snapshot, &request_id,
                                 &status_code, &result)) {
      goto cleanup;
    }
    if (status_code != 200) {
      log_debug("  [AMPR] metadata check returned HTTP %d: %s", status_code,
                snapshot->url);
      goto cleanup;
    }
    if (!try_read_remote_modified_time(request_id, &remote_modified_time)) {
      log_debug("  [AMPR] response has no valid Last-Modified header");
      goto cleanup;
    }
    if (remote_modified_time <= local_modified_time) {
      result = AMPR_UPDATE_UNCHANGED;
      goto cleanup;
    }

    clear_active_request(request_id);
    (void)sceHttpDeleteRequest(request_id);
    request_id = -1;
  } else {
    log_debug("  [AMPR] emulator is missing; downloading: %s", destination);
  }

  if (!update_snapshot_is_current(snapshot)) {
    result = AMPR_UPDATE_CANCELLED;
    goto cleanup;
  }
  if (!ensure_emulators_directory(snapshot->emulators_path)) {
    log_debug("  [AMPR] cannot use emulator folder %s: %s",
              snapshot->emulators_path, strerror(errno));
    goto cleanup;
  }

  status_code = 0;
  if (!create_and_send_request(connection_id, "GET", snapshot, &request_id,
                               &status_code, &result)) {
    goto cleanup;
  }
  if (status_code != 200) {
    log_debug("  [AMPR] update download returned HTTP %d: %s", status_code,
              snapshot->url);
    goto cleanup;
  }

  if (destination_missing &&
      !try_read_remote_modified_time(request_id, &remote_modified_time)) {
    remote_modified_time = time(NULL);
    if (remote_modified_time == (time_t)-1) {
      log_debug("  [AMPR] cannot determine download modification time");
      goto cleanup;
    }
  }

  (void)unlink(temp_path);
  output_fd = open(temp_path, O_WRONLY | O_CREAT | O_EXCL, 0755);
  if (output_fd < 0) {
    log_debug("  [AMPR] cannot create temporary download %s: %s", temp_path,
              strerror(errno));
    goto cleanup;
  }
  temp_exists = true;

  buffer = malloc(AMPR_IO_BUFFER_SIZE);
  if (!buffer) {
    log_debug("  [AMPR] download buffer allocation failed");
    goto cleanup;
  }

  size_t total_size = 0;
  for (;;) {
    if (!update_snapshot_is_current(snapshot)) {
      result = AMPR_UPDATE_CANCELLED;
      goto cleanup;
    }
    int received = sceHttpReadData(request_id, buffer, AMPR_IO_BUFFER_SIZE);
    if (received < 0) {
      if (update_snapshot_is_current(snapshot))
        log_sce_failure("sceHttpReadData", received);
      else
        result = AMPR_UPDATE_CANCELLED;
      goto cleanup;
    }
    if (received == 0)
      break;
    if ((size_t)received > AMPR_MAX_DOWNLOAD_SIZE - total_size) {
      log_debug("  [AMPR] update exceeds the %u-byte size limit",
                (unsigned)AMPR_MAX_DOWNLOAD_SIZE);
      goto cleanup;
    }
    if (!write_all(output_fd, buffer, (size_t)received)) {
      log_debug("  [AMPR] write failed for %s: %s", temp_path,
                strerror(errno));
      goto cleanup;
    }
    total_size += (size_t)received;
  }

  if (total_size < 4u || fsync(output_fd) != 0) {
    log_debug("  [AMPR] incomplete download for %s: %s", temp_path,
              total_size < 4u ? "file is empty" : strerror(errno));
    goto cleanup;
  }
  if (close(output_fd) != 0) {
    output_fd = -1;
    log_debug("  [AMPR] close failed for %s: %s", temp_path, strerror(errno));
    goto cleanup;
  }
  output_fd = -1;
  free(buffer);
  buffer = NULL;

  if (!set_file_modified_time(temp_path, remote_modified_time)) {
    log_debug("  [AMPR] cannot preserve server modification time for %s: %s",
              temp_path, strerror(errno));
    goto cleanup;
  }

  if (!downloaded_file_is_sprx(temp_path)) {
    log_debug("  [AMPR] downloaded file has an invalid SELF/ELF header");
    goto cleanup;
  }

  if (snapshot->expected_sha256[0] != '\0') {
    char actual_sha256[MAX_AMPR_SHA256];
    if (!sha256_file_hex(temp_path, actual_sha256) ||
        !hex_digest_equals(actual_sha256, snapshot->expected_sha256)) {
      log_debug("  [AMPR] SHA-256 verification failed for %s", temp_path);
      goto cleanup;
    }
  }

  bool unchanged = false;
  if (!regular_files_equal(destination, temp_path, &unchanged)) {
    log_debug("  [AMPR] cannot compare %s: %s", destination, strerror(errno));
    goto cleanup;
  }
  if (!update_snapshot_is_current(snapshot) || ampr_update_busy()) {
    result = AMPR_UPDATE_CANCELLED;
    goto cleanup;
  }
  if (unchanged) {
    if (!set_file_modified_time(destination, remote_modified_time)) {
      log_debug("  [AMPR] cannot update modification time for %s: %s",
                destination, strerror(errno));
      goto cleanup;
    }
    result = AMPR_UPDATE_UNCHANGED;
    goto cleanup;
  }
  if (rename(temp_path, destination) != 0) {
    log_debug("  [AMPR] cannot replace %s: %s", destination, strerror(errno));
    goto cleanup;
  }
  temp_exists = false;
  result = AMPR_UPDATE_REPLACED;

cleanup:
  free(buffer);
  if (output_fd >= 0)
    (void)close(output_fd);
  if (request_id >= 0) {
    clear_active_request(request_id);
    (void)sceHttpDeleteRequest(request_id);
  }
  if (connection_id >= 0)
    (void)sceHttpDeleteConnection(connection_id);
  if (template_id >= 0)
    (void)sceHttpDeleteTemplate(template_id);
  if (http_id >= 0)
    (void)sceHttpTerm(http_id);
  if (ca_certificates_loaded)
    (void)sceSslUnloadCert(ssl_id);
  if (ssl_id >= 0)
    (void)sceSslTerm(ssl_id);
  if (net_pool_id >= 0)
    (void)sceNetPoolDestroy(net_pool_id);
  if (temp_exists)
    (void)unlink(temp_path);
  return result;
}

static void *ampr_updater_thread_main(void *unused) {
  (void)unused;

  pthread_mutex_lock(&g_ampr_updater.mutex);
  g_ampr_updater.wake_requested = false;
  if (!wait_for_update_event_locked(AMPR_INITIAL_CHECK_DELAY_SECONDS, false)) {
    pthread_mutex_unlock(&g_ampr_updater.mutex);
    return NULL;
  }

  while (!g_ampr_updater.stop_requested) {
    ampr_update_config_t snapshot;
    snapshot_update_config(&snapshot);
    g_ampr_updater.wake_requested = false;

    if (!snapshot.enabled) {
      while (!g_ampr_updater.stop_requested &&
             !g_ampr_updater.wake_requested) {
        int rc =
            pthread_cond_wait(&g_ampr_updater.cond, &g_ampr_updater.mutex);
        if (rc != 0) {
          log_debug("  [AMPR] disabled wait failed: %s", strerror(rc));
          pthread_mutex_unlock(&g_ampr_updater.mutex);
          return NULL;
        }
      }
      continue;
    }

    if (runtime_sleep_mode_active()) {
      while (!g_ampr_updater.stop_requested &&
             runtime_sleep_mode_active()) {
        g_ampr_updater.wake_requested = false;
        int rc =
            pthread_cond_wait(&g_ampr_updater.cond, &g_ampr_updater.mutex);
        if (rc != 0) {
          log_debug("  [AMPR] sleep wait failed: %s", strerror(rc));
          pthread_mutex_unlock(&g_ampr_updater.mutex);
          return NULL;
        }
      }
      if (g_ampr_updater.stop_requested)
        break;
      g_ampr_updater.wake_requested = false;
      if (!wait_for_update_event_locked(AMPR_INITIAL_CHECK_DELAY_SECONDS,
                                        true)) {
        break;
      }
      continue;
    }

    if (ampr_update_busy()) {
      if (!wait_for_update_event_locked(AMPR_BUSY_RETRY_SECONDS, true))
        break;
      continue;
    }

    pthread_mutex_unlock(&g_ampr_updater.mutex);
    log_debug("  [AMPR] checking emulator modification time: %s",
              snapshot.url);
    ampr_update_result_t result = check_and_update_ampr(&snapshot);
    if (result == AMPR_UPDATE_REPLACED) {
      log_debug("  [AMPR] emulator updated: %s/%s", snapshot.emulators_path,
                AMPR_FILE_NAME);
      notify_system_l10n(SM_L10N_AMPR_EMULATOR_UPDATED);
    } else if (result == AMPR_UPDATE_UNCHANGED) {
      log_debug("  [AMPR] emulator is already current");
    }
    pthread_mutex_lock(&g_ampr_updater.mutex);

    if (!g_ampr_updater.stop_requested &&
        !g_ampr_updater.wake_requested &&
        !wait_for_update_event_locked(AMPR_UPDATE_INTERVAL_SECONDS, true)) {
      break;
    }
  }
  pthread_mutex_unlock(&g_ampr_updater.mutex);
  return NULL;
}

bool sm_ampr_updater_start(void) {
  pthread_mutex_lock(&g_ampr_updater.mutex);
  if (g_ampr_updater.started) {
    pthread_mutex_unlock(&g_ampr_updater.mutex);
    return true;
  }

  g_ampr_updater.stop_requested = false;
  g_ampr_updater.wake_requested = true;
  g_ampr_updater.config_generation++;
  g_ampr_updater.active_request_id = -1;
  int rc = sm_thread_create(&g_ampr_updater.thread, false,
                          ampr_updater_thread_main, NULL);
  if (rc != 0) {
    g_ampr_updater.wake_requested = false;
    pthread_mutex_unlock(&g_ampr_updater.mutex);
    errno = rc;
    return false;
  }
  g_ampr_updater.started = true;
  pthread_mutex_unlock(&g_ampr_updater.mutex);
  return true;
}

void sm_ampr_updater_stop(void) {
  pthread_mutex_lock(&g_ampr_updater.mutex);
  if (!g_ampr_updater.started) {
    pthread_mutex_unlock(&g_ampr_updater.mutex);
    return;
  }
  g_ampr_updater.stop_requested = true;
  g_ampr_updater.wake_requested = true;
  g_ampr_updater.config_generation++;
  abort_active_request_locked();
  pthread_cond_broadcast(&g_ampr_updater.cond);
  pthread_mutex_unlock(&g_ampr_updater.mutex);

  (void)pthread_join(g_ampr_updater.thread, NULL);

  pthread_mutex_lock(&g_ampr_updater.mutex);
  g_ampr_updater.started = false;
  g_ampr_updater.stop_requested = false;
  g_ampr_updater.wake_requested = false;
  g_ampr_updater.active_request_id = -1;
  pthread_mutex_unlock(&g_ampr_updater.mutex);
}

void sm_ampr_updater_on_sleep_change(bool active) {
  pthread_mutex_lock(&g_ampr_updater.mutex);
  if (!g_ampr_updater.started) {
    pthread_mutex_unlock(&g_ampr_updater.mutex);
    return;
  }

  bool update_enabled = sm_config_options().auto_update_ampr_enabled;
  if (!update_enabled && g_ampr_updater.active_request_id < 0) {
    pthread_mutex_unlock(&g_ampr_updater.mutex);
    return;
  }

  if (active) {
    g_ampr_updater.config_generation++;
    abort_active_request_locked();
  }
  pthread_cond_broadcast(&g_ampr_updater.cond);
  pthread_mutex_unlock(&g_ampr_updater.mutex);
}

void sm_ampr_updater_on_config_reload(const runtime_config_t *old_cfg,
                                      const runtime_config_t *new_cfg) {
  if (!old_cfg || !new_cfg ||
      (old_cfg->auto_update_ampr_enabled ==
           new_cfg->auto_update_ampr_enabled &&
       strcmp(old_cfg->ampr_update_url, new_cfg->ampr_update_url) == 0 &&
       strcmp(old_cfg->ampr_sha256, new_cfg->ampr_sha256) == 0 &&
       strcmp(old_cfg->emulators_path, new_cfg->emulators_path) == 0)) {
    return;
  }

  pthread_mutex_lock(&g_ampr_updater.mutex);
  g_ampr_updater.config_generation++;
  g_ampr_updater.wake_requested = true;
  abort_active_request_locked();
  pthread_cond_broadcast(&g_ampr_updater.cond);
  pthread_mutex_unlock(&g_ampr_updater.mutex);
}

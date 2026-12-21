#include "log.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "edge_log_store.h"
#include "edge_protocol.h"
#include "edge_util.h"

static size_t append_escaped(char *output, size_t capacity, size_t offset,
                             const char *input, size_t limit) {
  size_t written = 0U;
  const unsigned char *cursor =
      (const unsigned char *)(input != NULL ? input : "");
  while (*cursor != '\0' && written < limit && offset + 1U < capacity) {
    const unsigned char value = *cursor++;
    char escaped = '\0';
    if (value == '\\')
      escaped = '\\';
    else if (value == '\t')
      escaped = 't';
    else if (value == '\n')
      escaped = 'n';
    else if (value == '\r')
      escaped = 'r';
    if (escaped != '\0') {
      if (written + 2U > limit || offset + 2U >= capacity)
        break;
      output[offset++] = '\\';
      output[offset++] = escaped;
      written += 2U;
    } else {
      output[offset++] = (char)(value >= 32U && value != 127U ? value : ' ');
      ++written;
    }
  }
  return offset;
}

void edge_log_write(const char *level, const char *source, const char *message,
                    const char *detail) {
  if (!edge_log_enabled(level))
    return;
  if (!edge_log_store_prepare(&edge_log_current))
    return;
  char line[512];
  const int prefix = snprintf(line, sizeof(line), "%" PRId64 "\t", edge_realtime_ms());
  if (prefix <= 0 || (size_t)prefix >= sizeof(line))
    return;
  size_t offset = (size_t)prefix;
  offset = append_escaped(line, sizeof(line), offset,
                          level != NULL ? level : "info", 8U);
  if (offset + 1U < sizeof(line))
    line[offset++] = '\t';
  offset = append_escaped(line, sizeof(line), offset,
                          source != NULL ? source : "node", 16U);
  if (offset + 1U < sizeof(line))
    line[offset++] = '\t';
  offset = append_escaped(line, sizeof(line), offset, message, 96U);
  if (offset + 1U < sizeof(line))
    line[offset++] = '\t';
  offset = append_escaped(line, sizeof(line), offset, detail, 128U);
  if (offset + 1U >= sizeof(line))
    return;
  line[offset++] = '\n';

  (void)edge_log_store_append(&edge_log_current, line, offset);
}

void edge_log_packet(const char *source, const char *direction,
                     const char *device, const uint8_t *data, size_t size) {
  if (!edge_log_enabled("debug") || data == NULL)
    return;
  char message[96];
  snprintf(message, sizeof(message), "%s packet",
           direction != NULL ? direction : "io");
  char detail[160];
  const int prefix = snprintf(
      detail, sizeof(detail),
      "device=%s bytes=%zu data=", device != NULL ? device : "unknown", size);
  size_t offset =
      prefix > 0 && (size_t)prefix < sizeof(detail) ? (size_t)prefix : 0U;
  size_t emitted = 0U;
  static const char digits[] = "0123456789abcdef";
  for (size_t index = 0U; index < size && offset + 3U < sizeof(detail);
       ++index) {
    if (index != 0U)
      detail[offset++] = ' ';
    detail[offset++] = digits[data[index] >> 4U];
    detail[offset++] = digits[data[index] & 0x0fU];
    ++emitted;
  }
  if (offset + 4U < sizeof(detail) && emitted < size) {
    detail[offset++] = ' ';
    detail[offset++] = '.';
    detail[offset++] = '.';
    detail[offset++] = '.';
  }
  detail[offset < sizeof(detail) ? offset : sizeof(detail) - 1U] = '\0';
  edge_log_write("debug", source, message, detail);
}

static void copy_unescaped(char *output, size_t capacity, const char *input) {
  if (capacity == 0U)
    return;
  size_t written = 0U;
  for (size_t index = 0U;
       input != NULL && input[index] != '\0' && written + 1U < capacity;
       ++index) {
    char value = input[index];
    if (value == '\\' && input[index + 1U] != '\0') {
      const char next = input[++index];
      value = next == 't'   ? '\t'
              : next == 'n' ? '\n'
              : next == 'r' ? '\r'
                            : next;
    }
    output[written++] = value;
  }
  output[written] = '\0';
}

static bool split_line(char *line, char **parts, size_t count) {
  if (line == NULL || parts == NULL || count == 0U)
    return false;
  parts[0] = line;
  size_t output = 1U;
  for (char *cursor = line; *cursor != '\0' && output < count; ++cursor) {
    if (*cursor == '\t') {
      *cursor = '\0';
      parts[output++] = cursor + 1;
    }
  }
  return output == count;
}

static bool parse_time_ms(const char *text, int64_t *output) {
  if (text == NULL || output == NULL)
    return false;
  char *end = NULL;
  errno = 0;
  const long long value = strtoll(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0')
    return false;
  *output = (int64_t)value;
  return true;
}

static bool matches(const iot_edge_v1_LogRequest *request, const char *level,
                    const char *source) {
  if (request == NULL)
    return false;
  if (request->level[0] != '\0' && strcmp(level, request->level) != 0)
    return false;
  if (request->source[0] != '\0' && strcmp(source, request->source) != 0)
    return false;
  return true;
}

static void append_line(char *line, const iot_edge_v1_LogRequest *request,
                        iot_edge_v1_LogResult *result, uint32_t limit) {
  char *parts[5] = {0};
  int64_t time = 0;
  if (result->lines_count >= limit || !split_line(line, parts, 5U) ||
      !parse_time_ms(parts[0], &time) || !matches(request, parts[1], parts[2]))
    return;
  iot_edge_v1_LogLine *output = &result->lines[result->lines_count++];
  output->time_ms = time;
  copy_unescaped(output->level, sizeof(output->level), parts[1]);
  copy_unescaped(output->source, sizeof(output->source), parts[2]);
  copy_unescaped(output->message, sizeof(output->message), parts[3]);
  copy_unescaped(output->detail, sizeof(output->detail), parts[4]);
}

static void read_reverse_file(const char *path,
                              const iot_edge_v1_LogRequest *request,
                              iot_edge_v1_LogResult *result, uint32_t limit) {
  FILE *input = fopen(path, "rb");
  if (input == NULL)
    return;
  if (fseek(input, 0, SEEK_END) != 0) {
    fclose(input);
    return;
  }
  long size = ftell(input);
  if (size <= 0L) {
    fclose(input);
    return;
  }
  if ((unsigned long)size > EDGE_LOG_MAX_FILE_BYTES * 2UL)
    size = (long)(EDGE_LOG_MAX_FILE_BYTES * 2UL);
  char *buffer = malloc((size_t)size + 1U);
  if (buffer == NULL) {
    fclose(input);
    return;
  }
  if (fseek(input, -size, SEEK_END) != 0) {
    free(buffer);
    fclose(input);
    return;
  }
  const size_t read = fread(buffer, 1U, (size_t)size, input);
  fclose(input);
  buffer[read] = '\0';

  size_t end = read;
  while (end != 0U && result->lines_count < limit) {
    while (end != 0U && (buffer[end - 1U] == '\n' || buffer[end - 1U] == '\r'))
      --end;
    if (end == 0U)
      break;
    size_t start = end;
    while (start != 0U && buffer[start - 1U] != '\n')
      --start;
    buffer[end] = '\0';
    append_line(buffer + start, request, result, limit);
    end = start;
  }
  free(buffer);
}

void edge_log_query(const iot_edge_v1_LogRequest *request,
                    iot_edge_v1_LogResult *result) {
  if (request == NULL || result == NULL)
    return;
  *result = (iot_edge_v1_LogResult)iot_edge_v1_LogResult_init_zero;
  if (request->request_id.size == 16U)
    edge_protocol_set_bytes(&result->request_id,
                            sizeof(result->request_id.bytes),
                            request->request_id.bytes, 16U);
  result->success = true;
  edge_copy_text(result->message, sizeof(result->message), "ok");
  if (!edge_log_store_prepare(&edge_log_current)) {
    result->success = false;
    edge_copy_text(result->message, sizeof(result->message),
              "log directory unavailable");
    return;
  }

  /* As before, return a best-effort snapshot if the read lock is unavailable. */
  const int lock = edge_log_store_lock(&edge_log_current, LOCK_SH);
  const uint32_t limit =
      request->limit == 0U || request->limit > EDGE_LOG_RESULT_LIMIT
          ? EDGE_LOG_RESULT_LIMIT
          : request->limit;
  for (unsigned index = 0U;
       index < edge_log_current.max_files && result->lines_count < limit; ++index) {
    char path[128];
    edge_log_store_path(&edge_log_current, index, path, sizeof(path));
    read_reverse_file(path, request, result, limit);
  }
  if (lock >= 0) {
    (void)flock(lock, LOCK_UN);
    (void)close(lock);
  }
}

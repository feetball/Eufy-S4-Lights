// Host build stand-in for the ESP-IDF web server, enough to drive
// server.cpp's handlers from server_main.cpp. Requests and replies are kept
// in memory; see fake_httpd.cpp.
#pragma once
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define CONFIG_LWIP_MAX_SOCKETS 16
#define HTTPD_SOCK_ERR_FAIL -1
#define HTTPD_SOCK_ERR_INVALID -2
#define HTTPD_SOCK_ERR_TIMEOUT -3

enum http_method { HTTP_DELETE = 0, HTTP_GET = 1, HTTP_HEAD = 2, HTTP_POST = 3, HTTP_PUT = 4 };
typedef enum http_method httpd_method_t;
typedef void* httpd_handle_t;

struct httpd_req_t {
  httpd_handle_t handle = nullptr;
  int method = HTTP_GET;
  char uri[513] = {};
  size_t content_len = 0;
  // the fake's own
  int fd = -1;
  std::string in;
  size_t inPos = 0;
  std::string status = "200 OK", type = "text/html";
  std::map<std::string, std::string> headers;
  std::string out;
  bool done = false;
};

typedef esp_err_t (*httpd_open_func_t)(httpd_handle_t, int);
typedef void (*httpd_close_func_t)(httpd_handle_t, int);
typedef bool (*httpd_uri_match_func_t)(const char*, const char*, size_t);
typedef void (*httpd_work_fn_t)(void*);

struct httpd_config_t {
  unsigned task_priority;
  size_t stack_size;
  int core_id;
  uint16_t server_port, ctrl_port, max_open_sockets, max_uri_handlers, max_resp_headers, backlog_conn;
  bool lru_purge_enable;
  uint16_t recv_wait_timeout, send_wait_timeout;
  httpd_open_func_t open_fn;
  httpd_close_func_t close_fn;
  httpd_uri_match_func_t uri_match_fn;
};
#define HTTPD_DEFAULT_CONFIG() \
  httpd_config_t { 5, 4096, 0, 80, 32768, 7, 8, 8, 5, false, 5, 5, nullptr, nullptr, nullptr }

struct httpd_uri_t {
  const char* uri;
  httpd_method_t method;
  esp_err_t (*handler)(httpd_req_t*);
  void* user_ctx;
};

bool httpd_uri_match_wildcard(const char* pattern, const char* uri, size_t length);
esp_err_t httpd_start(httpd_handle_t* handle, const httpd_config_t* config);
esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t* uri);
esp_err_t httpd_resp_set_status(httpd_req_t* r, const char* status);
esp_err_t httpd_resp_set_type(httpd_req_t* r, const char* type);
esp_err_t httpd_resp_set_hdr(httpd_req_t* r, const char* field, const char* value);
esp_err_t httpd_resp_send(httpd_req_t* r, const char* buf, ssize_t length);
esp_err_t httpd_resp_send_chunk(httpd_req_t* r, const char* buf, ssize_t length);
int httpd_req_recv(httpd_req_t* r, char* buf, size_t length);
int httpd_req_to_sockfd(httpd_req_t* r);
esp_err_t httpd_queue_work(httpd_handle_t handle, httpd_work_fn_t work, void* arg);
int httpd_socket_send(httpd_handle_t handle, int fd, const char* buf, size_t length, int flags);
esp_err_t httpd_sess_trigger_close(httpd_handle_t handle, int fd);

// For server_main.cpp. Both run as the server task would: one thing at a
// time, never alongside work queued by httpd_queue_work.
namespace fakehttpd {
void open(int fd);  // a new connection on socket `fd`
esp_err_t serve(httpd_req_t* r);
// The raw reply a worker sent on `fd`; empty after 20 s.
std::string waitReply(int fd);
}  // namespace fakehttpd

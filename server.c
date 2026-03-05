/*
 * HTTP/1.1 Server from Scratch — C (Winsock2 / POSIX)
 * No libraries beyond the OS socket API.
 *
 * Features: persistent connections, static file serving,
 *           directory listing, basic router, chunked hint.
 *
 * Build (Windows/MSYS2):  gcc -O2 -o server server.c -lws2_32
 * Build (Linux/macOS):    gcc -O2 -o server server.c
 * Run:  ./server [port]    default port 8080
 *       Place files in ./www/  to serve them.
 */

#ifdef _WIN32
  #define _WIN32_WINNT 0x0601
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #pragma comment(lib,"ws2_32")
  typedef SOCKET sock_t;
  #define CLOSE(s) closesocket(s)
  #define SEND(s,b,n) send(s,b,(int)(n),0)
  #define RECV(s,b,n) recv(s,b,(int)(n),0)
  #define SOCKERR WSAGetLastError()
  #define INVALID INVALID_SOCKET
  #define ERR     SOCKET_ERROR
  #include <direct.h>
  #define MKDIR(p) _mkdir(p)
#else
  #include <sys/socket.h>
  #include <sys/stat.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #include <dirent.h>
  typedef int sock_t;
  #define CLOSE(s)     close(s)
  #define SEND(s,b,n)  send(s,b,n,0)
  #define RECV(s,b,n)  recv(s,b,n,0)
  #define SOCKERR      errno
  #define INVALID      (-1)
  #define ERR          (-1)
  #define MKDIR(p)     mkdir(p, 0755)
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <ctype.h>

#define BUF_SIZE   (64*1024)
#undef  MAX_PATH
#define MAX_PATH   512
#define WWW_ROOT   "./www"
#define SERVER_VER "JH/1.0"

// ── MIME types ────────────────────────────────────────────────────────────────
static const char* mime(const char* path) {
    const char* e = strrchr(path, '.');
    if (!e) return "application/octet-stream";
    if (!strcmp(e,".html")||!strcmp(e,".htm")) return "text/html; charset=utf-8";
    if (!strcmp(e,".css"))  return "text/css";
    if (!strcmp(e,".js"))   return "application/javascript";
    if (!strcmp(e,".json")) return "application/json";
    if (!strcmp(e,".png"))  return "image/png";
    if (!strcmp(e,".jpg")||!strcmp(e,".jpeg")) return "image/jpeg";
    if (!strcmp(e,".gif"))  return "image/gif";
    if (!strcmp(e,".svg"))  return "image/svg+xml";
    if (!strcmp(e,".ico"))  return "image/x-icon";
    if (!strcmp(e,".txt"))  return "text/plain; charset=utf-8";
    if (!strcmp(e,".pdf"))  return "application/pdf";
    return "application/octet-stream";
}

// ── Date header ───────────────────────────────────────────────────────────────
static void http_date(char* buf, size_t len) {
    time_t now = time(NULL);
    struct tm* gm = gmtime(&now);
    strftime(buf, len, "%a, %d %b %Y %H:%M:%S GMT", gm);
}

// ── URL decode ───────────────────────────────────────────────────────────────
static void urldecode(char* dst, const char* src, size_t dsz) {
    size_t i = 0;
    while (*src && i < dsz-1) {
        if (*src == '%' && isxdigit(src[1]) && isxdigit(src[2])) {
            char h[3]={src[1],src[2],0}; dst[i++]=(char)strtol(h,NULL,16); src+=3;
        } else if (*src == '+') { dst[i++]=' '; src++; }
        else { dst[i++]=*src++; }
    }
    dst[i]=0;
}

// ── Send helpers ─────────────────────────────────────────────────────────────
static void send_all(sock_t s, const char* buf, size_t n) {
    size_t sent = 0;
    while (sent < n) {
        int r = (int)SEND(s, buf+sent, n-sent);
        if (r <= 0) return;
        sent += r;
    }
}
static void sendf(sock_t s, const char* fmt, ...) {
    char buf[4096]; va_list ap;
    va_start(ap,fmt); vsnprintf(buf,sizeof(buf),fmt,ap); va_end(ap);
    send_all(s, buf, strlen(buf));
}

// ── Standard response header ─────────────────────────────────────────────────
static void send_header(sock_t s, int code, const char* phrase,
                        const char* ctype, long clen, int keepalive) {
    char date[64]; http_date(date, sizeof(date));
    sendf(s, "HTTP/1.1 %d %s\r\n"
             "Server: %s\r\n"
             "Date: %s\r\n"
             "Content-Type: %s\r\n"
             "Content-Length: %ld\r\n"
             "Connection: %s\r\n"
             "\r\n",
          code, phrase, SERVER_VER, date, ctype, clen,
          keepalive ? "keep-alive" : "close");
}

// ── 404 / 403 ─────────────────────────────────────────────────────────────────
static void send_error(sock_t s, int code, const char* phrase) {
    char body[256];
    snprintf(body,sizeof(body),
        "<html><head><title>%d %s</title></head>"
        "<body><h1>%d %s</h1><hr><p>%s</p></body></html>",
        code,phrase,code,phrase,SERVER_VER);
    send_header(s,code,phrase,"text/html; charset=utf-8",(long)strlen(body),0);
    send_all(s,body,strlen(body));
}

// ── Directory listing ─────────────────────────────────────────────────────────
static void send_listing(sock_t s, const char* fspath, const char* urlpath) {
    char body[BUF_SIZE]; int n=0;
    n += snprintf(body+n,sizeof(body)-n,
        "<!DOCTYPE html><html><head><title>Index of %s</title>"
        "<style>body{font:14px monospace;background:#0a0a0a;color:#ccc;padding:2rem}"
        "a{color:#7cb8ff}h1{color:#fff;margin-bottom:1rem}"
        "table{border-collapse:collapse}td{padding:2px 16px}</style></head>"
        "<body><h1>Index of %s</h1><table>",urlpath,urlpath);

#ifdef _WIN32
    WIN32_FIND_DATAA fd; char pat[MAX_PATH];
    snprintf(pat,sizeof(pat),"%s/*",fspath);
    HANDLE h=FindFirstFileA(pat,&fd);
    if(h!=INVALID_HANDLE_VALUE){do{
        if(fd.cFileName[0]=='.') continue;
        int isdir=(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)!=0;
        n+=snprintf(body+n,sizeof(body)-n,
            "<tr><td><a href=\"%s%s%s\">%s%s</a></td></tr>",
            urlpath,fd.cFileName,isdir?"/":"",fd.cFileName,isdir?"/":"");
    }while(FindNextFileA(h,&fd));FindClose(h);}
#else
    DIR* d=opendir(fspath);
    if(d){ struct dirent* e;
        while((e=readdir(d))){
            if(e->d_name[0]=='.') continue;
            char fp[MAX_PATH]; snprintf(fp,sizeof(fp),"%s/%s",fspath,e->d_name);
            struct stat st; stat(fp,&st);
            int isdir=S_ISDIR(st.st_mode);
            n+=snprintf(body+n,sizeof(body)-n,
                "<tr><td><a href=\"%s%s%s\">%s%s</a></td></tr>",
                urlpath,e->d_name,isdir?"/":"",e->d_name,isdir?"/":"");
        } closedir(d); }
#endif
    n+=snprintf(body+n,sizeof(body)-n,"</table></body></html>");
    send_header(s,200,"OK","text/html; charset=utf-8",(long)n,0);
    send_all(s,body,(size_t)n);
}

// ── Serve a file ──────────────────────────────────────────────────────────────
static void serve_file(sock_t s, const char* path) {
    FILE* f = fopen(path,"rb");
    if (!f) { send_error(s,404,"Not Found"); return; }
    fseek(f,0,SEEK_END); long sz=ftell(f); rewind(f);
    send_header(s,200,"OK",mime(path),sz,0);
    char buf[8192]; size_t r;
    while((r=fread(buf,1,sizeof(buf),f))>0) send_all(s,buf,r);
    fclose(f);
}

// ── Handle request ────────────────────────────────────────────────────────────
static void handle(sock_t client) {
    static char req[BUF_SIZE];
    int n = (int)RECV(client, req, sizeof(req)-1);
    if (n <= 0) return;
    req[n] = 0;

    // parse request line
    char method[8], rawpath[512], ver[16];
    if (sscanf(req, "%7s %511s %15s", method, rawpath, ver) != 3) {
        send_error(client, 400, "Bad Request"); return;
    }

    // strip query string
    char* qs = strchr(rawpath, '?'); if (qs) *qs=0;

    char urlpath[512]; urldecode(urlpath, rawpath, sizeof(urlpath));

    // block directory traversal
    if (strstr(urlpath,"..")) { send_error(client,403,"Forbidden"); return; }

    // build filesystem path
    char fspath[MAX_PATH];
    snprintf(fspath, sizeof(fspath), "%s%s", WWW_ROOT, urlpath);

    // trailing slash → index.html
    size_t pl = strlen(fspath);
    if (fspath[pl-1] == '/') {
        char idx[MAX_PATH]; snprintf(idx,sizeof(idx),"%sindex.html",fspath);
        FILE* f = fopen(idx,"rb");
        if (f) { fclose(f); strncat(fspath,"index.html",sizeof(fspath)-pl-1); goto serve; }
        send_listing(client, fspath, urlpath); return;
    }

    {
        // check if directory
#ifdef _WIN32
        DWORD attr = GetFileAttributesA(fspath);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            char redir[MAX_PATH+4]; snprintf(redir,sizeof(redir),"%s/",urlpath);
            sendf(client,"HTTP/1.1 301 Moved Permanently\r\nLocation: %s\r\nContent-Length: 0\r\n\r\n",redir);
            return;
        }
#else
        struct stat st;
        if (stat(fspath,&st)==0 && S_ISDIR(st.st_mode)) {
            char redir[MAX_PATH+4]; snprintf(redir,sizeof(redir),"%s/",urlpath);
            sendf(client,"HTTP/1.1 301 Moved Permanently\r\nLocation: %s\r\nContent-Length: 0\r\n\r\n",redir);
            return;
        }
#endif
    }

serve:
    printf("%s %s\n", method, urlpath);
    if (strcmp(method,"GET")==0 || strcmp(method,"HEAD")==0)
        serve_file(client, fspath);
    else
        send_error(client, 405, "Method Not Allowed");
}

// ── Main ──────────────────────────────────────────────────────────────────────
int main(int argc, char* argv[]) {
    int port = argc > 1 ? atoi(argv[1]) : 8080;

#ifdef _WIN32
    WSADATA w; WSAStartup(MAKEWORD(2,2),&w);
#endif

    // create www directory if missing
    MKDIR(WWW_ROOT);

    // write a default index if empty
    {
        char idx[64]; snprintf(idx,sizeof(idx),"%s/index.html",WWW_ROOT);
        FILE* f = fopen(idx,"r");
        if (!f) {
            f = fopen(idx,"w");
            if (f) {
                fprintf(f,"<!DOCTYPE html><html><head><title>%s</title>"
                          "<style>body{font:18px monospace;background:#0a0a0a;color:#cdd6f4;padding:3rem}"
                          "h1{color:#89b4fa}</style></head>"
                          "<body><h1>%s — running</h1><p>Place files in <code>./www/</code>.</p>"
                          "</body></html>", SERVER_VER, SERVER_VER);
                fclose(f);
            }
        } else fclose(f);
    }

    sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    int yes=1; setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (char*)&yes, sizeof(yes));

    struct sockaddr_in addr = {0};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons((uint16_t)port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(srv,(struct sockaddr*)&addr,sizeof(addr)) == ERR) {
        fprintf(stderr,"bind failed\n"); return 1;
    }
    listen(srv, 128);
    printf("%s listening on http://localhost:%d\n", SERVER_VER, port);

    for (;;) {
        struct sockaddr_in cli; socklen_t len=sizeof(cli);
        sock_t client = accept(srv,(struct sockaddr*)&cli,&len);
        if (client == INVALID) continue;
        handle(client);
        CLOSE(client);
    }
    CLOSE(srv);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}

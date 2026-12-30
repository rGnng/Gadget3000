#include "app_web.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_camera.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "lwip/sockets.h"

#include "app_camera.h"
#include "app_config.h"
#include "app_net.h"
#include "app_osd.h"

#define TAG "app_web"

#define PART_BOUNDARY "frame"
static const char *STREAM_CONTENT_TYPE = "multipart/x-mixed-replace; boundary=" PART_BOUNDARY;
static const char *STREAM_BOUNDARY     = "\r\n--" PART_BOUNDARY "\r\n";
static const char *STREAM_PART         = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

/* ---------- Small string helpers ---------- */
static void html_escape(const char *src, char *dst, size_t cap)
{
    size_t o = 0;
    for (const char *p = src ? src : ""; *p && o + 6 < cap; p++) {
        if (*p == '&')       { memcpy(dst + o, "&amp;", 5);  o += 5; }
        else if (*p == '<')  { memcpy(dst + o, "&lt;", 4);   o += 4; }
        else if (*p == '>')  { memcpy(dst + o, "&gt;", 4);   o += 4; }
        else if (*p == '"')  { memcpy(dst + o, "&quot;", 6); o += 6; }
        else                 { dst[o++] = *p; }
    }
    dst[o] = '\0';
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, size_t slen, char *dst, size_t dcap)
{
    size_t o = 0;
    for (size_t i = 0; i < slen && o + 1 < dcap; i++) {
        if (src[i] == '+') {
            dst[o++] = ' ';
        } else if (src[i] == '%' && i + 2 < slen) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[o++] = (char)((hi << 4) | lo);
                i += 2;
            } else {
                dst[o++] = src[i];
            }
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

static bool form_get(const char *body, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t plen = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', plen);
        if (eq && (size_t)(eq - p) == klen && memcmp(p, key, klen) == 0) {
            url_decode(eq + 1, plen - klen - 1, out, cap);
            return true;
        }
        p = amp ? (amp + 1) : NULL;
    }
    return false;
}

static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
}

static esp_err_t read_post_body(httpd_req_t *req, char **out_buf)
{
    size_t len = req->content_len;
    if (len > 4096) return ESP_ERR_INVALID_SIZE;
    char *buf = calloc(1, len + 1);
    if (!buf) return ESP_ERR_NO_MEM;
    size_t got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(buf);
            return ESP_FAIL;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    *out_buf = buf;
    return ESP_OK;
}

/* ---------- Port 80 Handlers (Ultra-simple Web UI) ---------- */
static esp_err_t handle_index(httpd_req_t *req)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    app_net_status_t st;
    app_net_get_status(&st);

    char *html = malloc(12288);
    if (!html) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    char e_host[64], e_ssid[128], e_ntp[128], e_wg_addr[64], e_wg_pub[128], e_wg_ep[256], e_wg_allow[256];
    html_escape(cfg.hostname, e_host, sizeof(e_host));
    html_escape(cfg.wifi_ssid, e_ssid, sizeof(e_ssid));
    html_escape(cfg.ntp_server, e_ntp, sizeof(e_ntp));
    html_escape(cfg.wg_address, e_wg_addr, sizeof(e_wg_addr));
    html_escape(cfg.wg_pubkey, e_wg_pub, sizeof(e_wg_pub));
    html_escape(cfg.wg_endpoint, e_wg_ep, sizeof(e_wg_ep));
    html_escape(cfg.wg_allowed, e_wg_allow, sizeof(e_wg_allow));

    const char *lan_ip = st.wifi_connected ? st.wifi_ip : "192.168.4.1";
    char hs_info[48] = "";
    if (st.wg_last_handshake > 0) {
        time_t now = time(NULL);
        long age = (now > st.wg_last_handshake) ? (long)(now - st.wg_last_handshake) : 0;
        snprintf(hs_info, sizeof(hs_info), " (handshake %lds ago)", age);
    }

    int n = 0;
    n += snprintf(html + n, 12288 - n,
        "<!doctype html><html><head><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>M5Cam</title>"
        "<style>"
        "body{font:14px/1.4 system-ui,sans-serif;max-width:520px;margin:16px auto;padding:0 12px;color:#111;background:#fafafa}"
        "h1{font-size:18px;margin:0 0 10px}h2{font-size:14px;margin:14px 0 6px;border-bottom:1px solid #ddd;padding-bottom:3px}"
        ".box{background:#fff;border:1px solid #ddd;padding:10px;border-radius:4px;margin-bottom:12px}"
        "label{display:block;font-size:12px;color:#444;margin:7px 0 2px}"
        "input[type=text],input[type=password],input[type=number],select{width:100%%;box-sizing:border-box;padding:6px 8px;border:1px solid #ccc;border-radius:3px;font-size:13px}"
        ".row{display:flex;gap:8px}.row>div{flex:1}"
        ".chk{display:flex;align-items:center;gap:6px;margin:8px 0;font-size:13px;color:#111}"
        "button{padding:8px 12px;border:1px solid #333;background:#222;color:#fff;border-radius:3px;cursor:pointer;font-size:13px}"
        "button.sec{background:#fff;color:#222}"
        "code{background:#eee;padding:1px 4px;border-radius:2px;font-size:12px;word-break:break-all}"
        "img{width:100%%;max-height:260px;object-fit:contain;background:#000;border-radius:3px;display:block;margin-bottom:6px}"
        "</style></head><body>"
        "<h1>M5Cam Stream</h1>"
        "<div class=box>"
        "<img id=p src='/snapshot' alt='preview'>"
        "<div style='font-size:12px'>"
        "Cam: <b>%s</b> | Wi-Fi: <b>%s</b>%s<br>"
        "WG: <b>%s</b>%s%s%s%s<br>"
        "Tab5 LAN: <code>http://%s:81/stream</code><br>"
        "mDNS: <code>http://%s.local/</code> &middot; <code>http://%s.local:81/stream</code><br>",
        app_camera_sensor_name(),
        st.wifi_connected ? st.wifi_ip : (st.ap_active ? st.ap_ssid : "connecting"),
        st.wifi_connected ? "" : " (AP 192.168.4.1)",
        app_net_wg_state_str(st.wg_state),
        st.wg_ip[0] ? " " : "", st.wg_ip,
        hs_info[0] ? hs_info : (st.wg_err[0] ? " - " : ""),
        hs_info[0] ? "" : st.wg_err,
        lan_ip, e_host, e_host);

    if (st.wg_ip[0]) {
        n += snprintf(html + n, 12288 - n,
            "Tab5 WG: <code>http://%s:81/stream</code><br>", st.wg_ip);
    }

    n += snprintf(html + n, 12288 - n,
        "<div style='margin-top:6px'>"
        "<a href='#' onclick=\"window.open('http://'+location.hostname+':81/stream','_blank');return false\">Open Stream</a> &middot; "
        "<a href='#' onclick=\"document.getElementById('p').src='/snapshot?t='+Date.now();return false\">Refresh</a>"
        "</div></div></div>");

    n += snprintf(html + n, 12288 - n,
        "<form class=box method=POST action='/save'>"
        "<h2>Wi-Fi</h2>"
        "<label>Hostname (.local)</label><input type=text name=hostname value=\"%s\" placeholder='m5cam' maxlength=31>"
        "<label>SSID</label><input type=text name=wifi_ssid value=\"%s\" maxlength=32>"
        "<label>Password</label><input type=password name=wifi_pass placeholder=\"%s\" maxlength=64>"
        "<label class=chk><input type=checkbox name=ap_always value=1%s> Keep AP On (%s / 192.168.4.1)</label>",
        e_host, e_ssid, cfg.wifi_pass[0] ? "(saved, blank to keep)" : "",
        cfg.ap_always ? " checked" : "", st.ap_ssid);

    n += snprintf(html + n, 12288 - n,
        "<h2>WireGuard</h2>"
        "<div style='display:flex;align-items:center;justify-content:space-between;gap:8px'>"
        "<label class=chk style='margin:4px 0'><input type=checkbox name=wg_en value=1%s> Enable WireGuard</label>"
        "<button type=button class=sec style='padding:4px 8px;font-size:12px' onclick=\"var b=document.getElementById('wgb');b.style.display=b.style.display=='none'?'block':'none'\">Import Config</button></div>"
        "<div id=wgb style='display:none;margin:6px 0'>"
        "<textarea id=wgt rows=6 placeholder='Paste WireGuard config here...' style='width:100%%;box-sizing:border-box;font:12px monospace;padding:6px;border:1px solid #ccc;border-radius:3px'></textarea>"
        "<button type=button class=sec style='margin-top:4px;padding:4px 10px;font-size:12px' onclick='wgImp()'>Parse &amp; Fill</button></div>"
        "<div id=wgm style='font-size:12px;color:#060;margin-bottom:4px'></div>"
        "<div class=row><div><label>Address (CIDR)</label>"
        "<input type=text name=wg_addr value=\"%s\" placeholder='10.8.0.5/24' maxlength=23></div>"
        "<div><label>Keepalive (s)</label>"
        "<input type=number name=wg_ka value='%u' min=0 max=600></div></div>"
        "<label>Private Key</label><input type=password name=wg_priv placeholder=\"%s\" maxlength=47>"
        "<label>Peer Public Key</label><input type=text name=wg_pub value=\"%s\" maxlength=47>"
        "<label>Preshared Key (optional)</label><input type=password name=wg_psk placeholder=\"%s\" maxlength=47>"
        "<div class=row><div style='flex:2'><label>Endpoint Host / IP</label>"
        "<input type=text name=wg_ep value=\"%s\" placeholder='vpn.example.com' maxlength=95></div>"
        "<div><label>Port</label>"
        "<input type=number name=wg_port value='%u' min=1 max=65535></div></div>"
        "<label>Allowed IPs</label><input type=text name=wg_allow value=\"%s\" placeholder='0.0.0.0/0' maxlength=95>"
        "<label class=chk><input type=checkbox name=wg_def value=1%s> Default Route via WireGuard</label>",
        cfg.wg_enable ? " checked" : "",
        e_wg_addr, (unsigned)cfg.wg_keepalive,
        cfg.wg_privkey[0] ? "(saved, blank to keep)" : "base64 private key",
        e_wg_pub,
        cfg.wg_psk[0] ? "(saved, blank to keep, - to clear)" : "(none)",
        e_wg_ep, (unsigned)cfg.wg_port,
        e_wg_allow,
        cfg.wg_default_route ? " checked" : "");

    n += snprintf(html + n, 12288 - n,
        "<h2>Camera</h2>"
        "<div class=row><div><label>Resolution</label><select name=cam_fs>"
        "<option value=0%s>320x240 (4:3 QVGA)</option>"
        "<option value=1%s>640x480 (4:3 VGA)</option>"
        "<option value=2%s>800x600 (4:3 SVGA)</option>"
        "<option value=3%s>640x360 (16:9 nHD)</option>"
        "<option value=4%s>896x504 (16:9 qHD)</option>"
        "</select></div>"
        "<div><label>Quality (8-40)</label>"
        "<input type=number name=cam_q value='%u' min=8 max=40></div>"
        "<div><label>FPS Limit</label><select name=cam_fps>"
        "<option value=0%s>Max</option>"
        "<option value=20%s>20</option>"
        "<option value=15%s>15</option>"
        "<option value=10%s>10</option>"
        "<option value=5%s>5</option>"
        "</select></div></div>"
        "<div class=row>"
        "<label class=chk><input type=checkbox name=cam_hm value=1%s> H-Mirror</label>"
        "<label class=chk><input type=checkbox name=cam_vf value=1%s> V-Flip</label>"
        "<label class=chk><input type=checkbox name=cam_osd value=1%s> OSD</label>"
        "<label class=chk><input type=checkbox name=cam_rssi value=1%s> RSSI/VPN</label>"
        "<label class=chk><input type=checkbox name=led_en value=1%s> LED</label>"
        "</div>"
        "<div class=row><div style='flex:2'><label>NTP Server</label>"
        "<input type=text name=ntp_srv value=\"%s\" placeholder='pool.ntp.org' maxlength=63></div>"
        "<div><label>TZ (UTC+)</label>"
        "<input type=number name=tz_off value='%d' min=-12 max=14></div></div>"
        "<div class=row style='margin-top:12px'>"
        "<button type=submit>Save &amp; Reboot</button>"
        "<button type=submit formaction='/cam' class=sec>Apply Camera</button>"
        "<button type=submit formaction='/reboot' class=sec>Reboot</button>"
        "</div></form>"
        "<script>"
        "function wgImp(){"
        "var t=document.getElementById('wgt').value;if(!t.trim())return;"
        "var fm=document.forms[0],sec='',lines=t.split(/\\r?\\n/);"
        "for(var i=0;i<lines.length;i++){"
        "var l=lines[i].replace(/#.*$/,'').trim();if(!l)continue;"
        "if(l[0]=='['){sec=l.toLowerCase();continue;}"
        "var eq=l.indexOf('=');if(eq<0)continue;"
        "var k=l.slice(0,eq).trim().toLowerCase(),v=l.slice(eq+1).trim();"
        "if(k=='privatekey')fm.wg_priv.value=v;"
        "else if(k=='address'){var a=v.split(',').map(function(x){return x.trim();}).filter(function(x){return x&&x.indexOf(':')<0;});if(a.length)fm.wg_addr.value=a[0];}"
        "else if(k=='publickey')fm.wg_pub.value=v;"
        "else if(k=='presharedkey')fm.wg_psk.value=v;"
        "else if(k=='persistentkeepalive')fm.wg_ka.value=v;"
        "else if(k=='allowedips'){var a=v.split(',').map(function(x){return x.trim();}).filter(function(x){return x&&x.indexOf(':')<0;});if(a.length)fm.wg_allow.value=a.join(',');}"
        "else if(k=='endpoint'){var c=v.lastIndexOf(':');if(c>0){fm.wg_ep.value=v.slice(0,c).replace(/^\\[|\\]$/g,'');fm.wg_port.value=v.slice(c+1);}else fm.wg_ep.value=v;}"
        "}"
        "fm.wg_en.checked=true;"
        "document.getElementById('wgt').value='';"
        "document.getElementById('wgb').style.display='none';"
        "document.getElementById('wgm').textContent='Parsed! Click Save & Reboot';"
        "}"
        "</script></body></html>",
        cfg.cam_framesize == 0 ? " selected" : "",
        cfg.cam_framesize == 1 ? " selected" : "",
        cfg.cam_framesize == 2 ? " selected" : "",
        cfg.cam_framesize == 3 ? " selected" : "",
        cfg.cam_framesize == 4 ? " selected" : "",
        (unsigned)cfg.cam_quality,
        cfg.cam_fps_limit == 0  ? " selected" : "",
        cfg.cam_fps_limit == 20 ? " selected" : "",
        cfg.cam_fps_limit == 15 ? " selected" : "",
        cfg.cam_fps_limit == 10 ? " selected" : "",
        cfg.cam_fps_limit == 5  ? " selected" : "",
        cfg.cam_hmirror ? " checked" : "",
        cfg.cam_vflip   ? " checked" : "",
        cfg.cam_osd     ? " checked" : "",
        cfg.cam_rssi    ? " checked" : "",
        cfg.led_enable  ? " checked" : "",
        e_ntp,
        (int)cfg.tz_offset);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, html, n);
    free(html);
    return err;
}

static void parse_camera_fields(const char *body, app_cfg_t *cfg)
{
    char val[32];
    if (form_get(body, "cam_fs", val, sizeof(val)))  cfg->cam_framesize = (uint8_t)atoi(val);
    if (form_get(body, "cam_q", val, sizeof(val)))   cfg->cam_quality   = (uint8_t)atoi(val);
    if (form_get(body, "cam_fps", val, sizeof(val))) cfg->cam_fps_limit = (uint8_t)atoi(val);
    if (form_get(body, "tz_off", val, sizeof(val)))  cfg->tz_offset     = (int8_t)atoi(val);
    cfg->cam_hmirror = form_get(body, "cam_hm", val, sizeof(val));
    cfg->cam_vflip   = form_get(body, "cam_vf", val, sizeof(val));
    cfg->cam_osd     = form_get(body, "cam_osd", val, sizeof(val));
    cfg->cam_rssi    = form_get(body, "cam_rssi", val, sizeof(val));
    cfg->led_enable  = form_get(body, "led_en", val, sizeof(val));
}

static esp_err_t handle_save(httpd_req_t *req)
{
    char *body = NULL;
    if (read_post_body(req, &body) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    app_cfg_t cfg;
    app_cfg_get(&cfg);

    char val[128];
    if (form_get(body, "hostname", val, sizeof(val))) {
        strlcpy(cfg.hostname, val, sizeof(cfg.hostname));
    }
    if (form_get(body, "ntp_srv", val, sizeof(val))) {
        strlcpy(cfg.ntp_server, val, sizeof(cfg.ntp_server));
    }
    if (form_get(body, "wifi_ssid", val, sizeof(val))) {
        strlcpy(cfg.wifi_ssid, val, sizeof(cfg.wifi_ssid));
    }
    if (form_get(body, "wifi_pass", val, sizeof(val)) && val[0] != '\0') {
        strlcpy(cfg.wifi_pass, val, sizeof(cfg.wifi_pass));
    }
    cfg.ap_always = form_get(body, "ap_always", val, sizeof(val));

    cfg.wg_enable = form_get(body, "wg_en", val, sizeof(val));
    if (form_get(body, "wg_addr", val, sizeof(val)))  strlcpy(cfg.wg_address, val, sizeof(cfg.wg_address));
    if (form_get(body, "wg_priv", val, sizeof(val)) && val[0] != '\0') {
        strlcpy(cfg.wg_privkey, val, sizeof(cfg.wg_privkey));
    }
    if (form_get(body, "wg_pub", val, sizeof(val)))   strlcpy(cfg.wg_pubkey, val, sizeof(cfg.wg_pubkey));
    if (form_get(body, "wg_psk", val, sizeof(val)) && val[0] != '\0') {
        if (strcmp(val, "-") == 0) cfg.wg_psk[0] = '\0';
        else strlcpy(cfg.wg_psk, val, sizeof(cfg.wg_psk));
    }
    if (form_get(body, "wg_ep", val, sizeof(val)))    strlcpy(cfg.wg_endpoint, val, sizeof(cfg.wg_endpoint));
    if (form_get(body, "wg_port", val, sizeof(val)))  cfg.wg_port = (uint16_t)atoi(val);
    if (form_get(body, "wg_allow", val, sizeof(val))) strlcpy(cfg.wg_allowed, val, sizeof(cfg.wg_allowed));
    if (form_get(body, "wg_ka", val, sizeof(val)))    cfg.wg_keepalive = (uint16_t)atoi(val);
    cfg.wg_default_route = form_get(body, "wg_def", val, sizeof(val));

    parse_camera_fields(body, &cfg);
    free(body);

    app_cfg_save(&cfg);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req,
        "<!doctype html><html><head><meta charset=utf-8>"
        "<meta http-equiv='refresh' content='5;url=/'>"
        "<title>Saved</title></head><body style='font:14px sans-serif;margin:24px'>"
        "Saved. Rebooting...</body></html>");

    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t handle_cam(httpd_req_t *req)
{
    char *body = NULL;
    if (read_post_body(req, &body) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    app_cfg_t cfg;
    app_cfg_get(&cfg);
    parse_camera_fields(body, &cfg);
    free(body);

    app_cfg_save(&cfg);
    app_camera_apply_cfg(&cfg);

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handle_reboot(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req,
        "<!doctype html><html><head><meta charset=utf-8>"
        "<meta http-equiv='refresh' content='5;url=/'>"
        "</head><body style='font:14px sans-serif;margin:24px'>Rebooting...</body></html>");
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t handle_snapshot(httpd_req_t *req)
{
    if (!app_camera_is_ready()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera not ready");
        return ESP_FAIL;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Capture failed");
        return ESP_FAIL;
    }
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    app_osd_frame_t *osd = malloc(sizeof(app_osd_frame_t));

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    esp_err_t err = ESP_OK;
    if (osd) {
        app_net_status_t nst;
        app_net_get_status(&nst);
        app_osd_patch_jpeg(fb->buf, fb->len, cfg.cam_osd, cfg.tz_offset, cfg.hostname,
                           cfg.cam_rssi, nst.wifi_connected, nst.wifi_rssi,
                           cfg.wg_enable, (nst.wg_state == WG_STATE_UP), osd);
        if (osd->prefix_len > 0) {
            err = httpd_resp_send_chunk(req, (const char *)osd->prefix, (ssize_t)osd->prefix_len);
        }
        if (err == ESP_OK && osd->mid_len > 0) {
            err = httpd_resp_send_chunk(req, (const char *)osd->mid, (ssize_t)osd->mid_len);
        }
        if (err == ESP_OK && osd->suffix_len > 0) {
            err = httpd_resp_send_chunk(req, (const char *)osd->suffix, (ssize_t)osd->suffix_len);
        }
        if (err == ESP_OK) {
            err = httpd_resp_send_chunk(req, NULL, 0);
        }
        free(osd);
    } else {
        err = httpd_resp_send(req, (const char *)fb->buf, (ssize_t)fb->len);
    }
    esp_camera_fb_return(fb);
    return err;
}

static esp_err_t handle_status(httpd_req_t *req)
{
    app_net_status_t st;
    app_net_get_status(&st);
    char buf[384];
    snprintf(buf, sizeof(buf),
        "{\"sensor\":\"%s\",\"cam_ready\":%s,\"wifi\":%s,\"wifi_ip\":\"%s\",\"rssi\":%d,"
        "\"ap\":%s,\"ap_ssid\":\"%s\",\"ntp\":%s,\"wg\":\"%s\",\"wg_ip\":\"%s\",\"wg_hs\":%lld}",
        app_camera_sensor_name(),
        app_camera_is_ready() ? "true" : "false",
        st.wifi_connected ? "true" : "false",
        st.wifi_ip, (int)st.wifi_rssi,
        st.ap_active ? "true" : "false",
        st.ap_ssid,
        st.time_synced ? "true" : "false",
        app_net_wg_state_str(st.wg_state),
        st.wg_ip,
        (long long)st.wg_last_handshake);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

/* ---------- Port 81 Handler (Dedicated MJPEG Stream) ---------- */
static esp_err_t handle_stream(httpd_req_t *req)
{
    if (!app_camera_is_ready()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera not ready");
        return ESP_FAIL;
    }

    int fd = httpd_req_to_sockfd(req);
    if (fd >= 0) {
        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        struct timeval tv = { .tv_sec = 4, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }

    esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
    if (res != ESP_OK) return res;
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");

    ESP_LOGI(TAG, "MJPEG client connected (fd=%d)", fd);
    app_osd_frame_t *osd = malloc(sizeof(app_osd_frame_t));
    char *hdr_pkt = malloc(APP_OSD_PREFIX_MAX + 128);
    int64_t last_rssi_us = 0;
    bool    cached_wifi  = false;
    int8_t  cached_rssi  = 0;
    bool    cached_wg_up = false;

    while (1) {
        int64_t t0 = esp_timer_get_time();

        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGW(TAG, "Camera capture failed");
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        app_cfg_t cfg;
        app_cfg_get(&cfg);

        const uint8_t *prefix_ptr = NULL;
        size_t prefix_len = 0;
        const uint8_t *mid_ptr = fb->buf;
        size_t mid_len = fb->len;
        const uint8_t *suffix_ptr = NULL;
        size_t suffix_len = 0;

        if (osd && cfg.cam_osd) {
            if (cfg.cam_rssi && (last_rssi_us == 0 || (t0 - last_rssi_us) >= 1000000LL)) {
                app_net_status_t nst;
                app_net_get_status(&nst);
                cached_wifi  = nst.wifi_connected;
                cached_rssi  = nst.wifi_rssi;
                cached_wg_up = (nst.wg_state == WG_STATE_UP);
                last_rssi_us = t0;
            }
            app_osd_patch_jpeg(fb->buf, fb->len, true, cfg.tz_offset, cfg.hostname,
                               cfg.cam_rssi, cached_wifi, cached_rssi,
                               cfg.wg_enable, cached_wg_up, osd);
            prefix_ptr = osd->prefix;
            prefix_len = osd->prefix_len;
            mid_ptr    = osd->mid;
            mid_len    = osd->mid_len;
            suffix_ptr = osd->suffix;
            suffix_len = osd->suffix_len;
        }

        size_t tot_len = prefix_len + mid_len + suffix_len;
        if (hdr_pkt) {
            int hlen = snprintf(hdr_pkt, 128, "%s" "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                                STREAM_BOUNDARY, (unsigned)tot_len);
            if (prefix_len > 0) {
                memcpy(hdr_pkt + hlen, prefix_ptr, prefix_len);
                hlen += (int)prefix_len;
            }
            res = httpd_resp_send_chunk(req, hdr_pkt, (ssize_t)hlen);
            if (res == ESP_OK && mid_len > 0) {
                res = httpd_resp_send_chunk(req, (const char *)mid_ptr, (ssize_t)mid_len);
            }
            if (res == ESP_OK && suffix_len > 0) {
                res = httpd_resp_send_chunk(req, (const char *)suffix_ptr, (ssize_t)suffix_len);
            }
        } else {
            char part_hdr[96];
            int hlen = snprintf(part_hdr, sizeof(part_hdr), STREAM_PART, (unsigned)tot_len);
            res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
            if (res == ESP_OK) res = httpd_resp_send_chunk(req, part_hdr, (ssize_t)hlen);
            if (res == ESP_OK && prefix_len > 0) res = httpd_resp_send_chunk(req, (const char *)prefix_ptr, (ssize_t)prefix_len);
            if (res == ESP_OK && mid_len > 0) res = httpd_resp_send_chunk(req, (const char *)mid_ptr, (ssize_t)mid_len);
            if (res == ESP_OK && suffix_len > 0) res = httpd_resp_send_chunk(req, (const char *)suffix_ptr, (ssize_t)suffix_len);
        }
        esp_camera_fb_return(fb);

        if (res != ESP_OK) {
            ESP_LOGI(TAG, "MJPEG client disconnected (fd=%d)", fd);
            break;
        }

        if (cfg.cam_fps_limit > 0) {
            int64_t target_us = 1000000LL / cfg.cam_fps_limit;
            int64_t elapsed = esp_timer_get_time() - t0;
            if (elapsed < target_us) {
                int64_t wait_ms = (target_us - elapsed) / 1000;
                if (wait_ms > 0) vTaskDelay(pdMS_TO_TICKS((uint32_t)wait_ms));
            }
        }
    }
    free(hdr_pkt);
    free(osd);
    return res;
}

esp_err_t app_web_start(void)
{
    /* Server 1: Port 80 — Config Web UI + Snapshot */
    httpd_handle_t ui_srv = NULL;
    httpd_config_t ui_cfg = HTTPD_DEFAULT_CONFIG();
    ui_cfg.server_port      = 80;
    ui_cfg.ctrl_port        = 32768;
    ui_cfg.stack_size       = 6144;
    ui_cfg.max_open_sockets = 5;
    ui_cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&ui_srv, &ui_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start UI server on :80: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris_ui[] = {
        { .uri = "/",         .method = HTTP_GET,  .handler = handle_index },
        { .uri = "/save",     .method = HTTP_POST, .handler = handle_save },
        { .uri = "/cam",      .method = HTTP_POST, .handler = handle_cam },
        { .uri = "/reboot",   .method = HTTP_POST, .handler = handle_reboot },
        { .uri = "/snapshot", .method = HTTP_GET,  .handler = handle_snapshot },
        { .uri = "/status",   .method = HTTP_GET,  .handler = handle_status },
    };
    for (size_t i = 0; i < sizeof(uris_ui) / sizeof(uris_ui[0]); i++) {
        httpd_register_uri_handler(ui_srv, &uris_ui[i]);
    }

    /* Server 2: Port 81 — Dedicated MJPEG Stream */
    httpd_handle_t st_srv = NULL;
    httpd_config_t st_cfg = HTTPD_DEFAULT_CONFIG();
    st_cfg.server_port      = 81;
    st_cfg.ctrl_port        = 32769;
    st_cfg.stack_size       = 6144;
    st_cfg.max_open_sockets = 3;
    st_cfg.lru_purge_enable = true;

    err = httpd_start(&st_srv, &st_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start stream server on :81: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t u_stream1 = { .uri = "/stream", .method = HTTP_GET, .handler = handle_stream };
    const httpd_uri_t u_stream2 = { .uri = "/",       .method = HTTP_GET, .handler = handle_stream };
    httpd_register_uri_handler(st_srv, &u_stream1);
    httpd_register_uri_handler(st_srv, &u_stream2);

    ESP_LOGI(TAG, "HTTP UI on :80, MJPEG stream on :81/stream");
    return ESP_OK;
}

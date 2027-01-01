#include "core/httpd_cfg.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"

#ifdef CONFIG_G3K_WEB_PORTAL
#include "core/nextcloud.h"
#include "core/sys_state.h"
#include "apps/app_elf.h"
#include "hal/hal_sdcard.h"
#include "ui/ui_shell.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/esp-bsp.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#endif

static const char *TAG = "g3k_cfg";

static StaticSemaphore_t     s_cfg_storage;
static uint32_t              s_cfg_generation;
static SemaphoreHandle_t     s_cfg_mtx      = NULL;
static g3k_cfg_provider_t    s_provider;
static bool                  s_has_provider = false;

void g3k_cfg_init(void)
{
    s_cfg_mtx = xSemaphoreCreateMutexStatic(&s_cfg_storage);
}

const g3k_cfg_provider_t *g3k_cfg_acquire(uint32_t *generation)
{
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    if (!s_has_provider) {
        xSemaphoreGive(s_cfg_mtx);
        return NULL;
    }
    if (generation) *generation = s_cfg_generation;
    return &s_provider;
}

void g3k_cfg_release(void)
{
    xSemaphoreGive(s_cfg_mtx);
}

void g3k_cfg_register(const g3k_cfg_provider_t *provider)
{
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    ++s_cfg_generation;
    if (provider && provider->app_id && provider->items && provider->item_count > 0) {
        s_provider     = *provider;
        s_has_provider = true;
        ESP_LOGI(TAG, "Registered config provider '%s' (%u items)",
                 provider->app_id, (unsigned)provider->item_count);
    } else {
        memset(&s_provider, 0, sizeof(s_provider));
        s_has_provider = false;
    }
    xSemaphoreGive(s_cfg_mtx);
}

void g3k_cfg_unregister(void)
{
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    if (s_has_provider) {
        ESP_LOGI(TAG, "Unregistered config provider '%s'", s_provider.app_id ? s_provider.app_id : "");
    }
    memset(&s_provider, 0, sizeof(s_provider));
    s_has_provider = false;
    xSemaphoreGive(s_cfg_mtx);
}

bool g3k_cfg_has_active(void)
{
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    bool has = s_has_provider;
    xSemaphoreGive(s_cfg_mtx);
    return has;
}

#ifdef CONFIG_G3K_WEB_PORTAL
static httpd_handle_t s_server = NULL;

/* ==================== HELPERS ==================== */
static const char *cfg_type_str(g3k_cfg_type_t t)
{
    switch (t) {
    case G3K_CFG_BOOL:   return "bool";
    case G3K_CFG_INT:    return "int";
    case G3K_CFG_SELECT: return "select";
    case G3K_CFG_STRING: return "string";
    case G3K_CFG_ACTION: return "action";
    default:             return "string";
    }
}

static const char *app_id_label(g3k_app_id_t id)
{
    switch (id) {
    case G3K_APP_LAUNCHER: return "Launcher";
    case G3K_APP_MARKDOWN: return "Markdown & Tables";
    case G3K_APP_SERIAL:   return "Serial Console";
    case G3K_APP_SSH:      return "Secure Shell";
    case G3K_APP_UVC:      return "UVC Capture";
    case G3K_APP_FILES:    return "File Manager";
    case G3K_APP_VIDEO:    return "Media Streaming";
    case G3K_APP_KVM:      return "KVM";
    case G3K_APP_TODO:     return "ToDo";
    case G3K_APP_SETTINGS: return "Settings";
    case G3K_APP_DICT:     return "Dictionary";
    case G3K_APP_CALC:     return "Calculator";
    case G3K_APP_WEATHER:  return "Weather";
    case G3K_APP_CALENDAR:   return "Calendar";
    case G3K_APP_NETDIAG:    return "NetDiag";
    case G3K_APP_TIMER:      return "Timer";
    case G3K_APP_ALARM:      return "Alarm Clock";
    case G3K_APP_WORLDCLOCK: return "World Clock";
    case G3K_APP_ELF_APPS:   return "ELF App";
    case G3K_APP_TELNET:   return "Telnet";
    default:               return "Gadget3000";
    }
}

static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *obj)
{
    char *txt = cJSON_PrintUnformatted(obj);
    if (!txt) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    if (status) httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, txt);
    free(txt);
    return err;
}

static bool valid_elf_name(const char *name)
{
    if (!name || !name[0]) return false;
    size_t len = strlen(name);
    if (len < 5 || len > 96) return false;
    if (strcasecmp(name + len - 4, ".elf") != 0) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
    }
    if (strstr(name, "..") != NULL) return false;
    return true;
}

static bool get_query_param(httpd_req_t *req, const char *key, char *out, size_t out_sz)
{
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen > 256) return false;
    char qbuf[260];
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK) return false;
    if (httpd_query_key_value(qbuf, key, out, out_sz) != ESP_OK) return false;
    return out[0] != '\0';
}

static char *read_req_body(httpd_req_t *req, size_t max_len)
{
    size_t total = req->content_len;
    if (total == 0 || total > max_len) return NULL;
    char *buf = malloc(total + 1);
    if (!buf) return NULL;
    size_t got = 0;
    while (got < total) {
        int r = httpd_req_recv(req, buf + got, total - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(buf);
            return NULL;
        }
        got += (size_t)r;
    }
    buf[total] = '\0';
    return buf;
}

/* ==================== BOOTSTRAP 5 UNIFIED WEB UI ==================== */
static const char k_index_html[] =
"<!doctype html>\n"
"<html lang=\"en\" data-bs-theme=\"dark\">\n"
"<head>\n"
"<meta charset=\"utf-8\">\n"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
"<title>Gadget3000</title>\n"
"<link rel=\"stylesheet\" href=\"https://cdn.jsdelivr.net/npm/bootstrap@5.3.3/dist/css/bootstrap.min.css\">\n"
"<style>\n"
":root{--g-bg:#0d1117;--g-card:#161b22;--g-border:#30363d;--g-text:#e6edf3;--g-muted:#8b949e;--g-accent:#3b82f6}\n"
"body{background:var(--g-bg);color:var(--g-text);font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;margin:0}\n"
".navbar{background:#11161d;border-bottom:1px solid var(--g-border);padding:.75rem 1rem}\n"
".container{max-width:860px;margin:0 auto;padding:1.25rem 1rem}\n"
".card{background:var(--g-card);border:1px solid var(--g-border);border-radius:.5rem;margin-bottom:1rem}\n"
".card-header{border-bottom:1px solid var(--g-border);font-weight:600;padding:.75rem 1rem;background:rgba(255,255,255,.02)}\n"
".card-body{padding:1rem}\n"
".cfg-row{padding:.65rem 0;border-bottom:1px solid rgba(255,255,255,.06)}\n"
".cfg-row:last-child{border-bottom:0;padding-bottom:0}\n"
".cfg-row:first-child{padding-top:0}\n"
".text-muted-g{color:var(--g-muted);font-size:.85rem}\n"
".badge-pill{display:inline-block;padding:.25rem .6rem;border-radius:999px;font-size:.78rem;background:#1f2937;border:1px solid var(--g-border)}\n"
"#toastBox{position:fixed;bottom:1rem;right:1rem;z-index:1080}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"<nav class=\"navbar navbar-expand navbar-dark\">\n"
"  <div class=\"container-fluid\" style=\"max-width:860px\">\n"
"    <span class=\"navbar-brand fw-semibold mb-0 h1\">Gadget3000</span>\n"
"    <div class=\"d-flex align-items-center gap-2\">\n"
"      <span id=\"navApp\" class=\"badge text-bg-primary\">...</span>\n"
"      <span id=\"navBat\" class=\"badge text-bg-secondary\">--%</span>\n"
"    </div>\n"
"  </div>\n"
"</nav>\n"
"<main class=\"container\">\n"
"  <ul class=\"nav nav-tabs mb-3\" role=\"tablist\">\n"
"    <li class=\"nav-item\"><button class=\"nav-link active\" id=\"tabCfgBtn\" onclick=\"showTab('cfg')\">App Config</button></li>\n"
"    <li class=\"nav-item\"><button class=\"nav-link\" id=\"tabAppsBtn\" onclick=\"showTab('apps')\">ELF Apps</button></li>\n"
"  </ul>\n"
"  <section id=\"paneCfg\">\n"
"    <div id=\"cfgRoot\"><div class=\"text-muted-g py-4 text-center\">Loading...</div></div>\n"
"  </section>\n"
"  <section id=\"paneApps\" class=\"d-none\">\n"
"    <div class=\"card\">\n"
"      <div class=\"card-header d-flex justify-content-between align-items-center\">\n"
"        <span>Installed ELF Apps (/sdcard/Gadget3000/apps)</span>\n"
"        <button class=\"btn btn-sm btn-outline-secondary\" onclick=\"loadApps()\">Refresh</button>\n"
"      </div>\n"
"      <div class=\"card-body\">\n"
"        <div id=\"appsList\" class=\"list-group list-group-flush mb-3\"></div>\n"
"        <div class=\"input-group\">\n"
"          <input type=\"file\" id=\"elfFile\" accept=\".elf\" class=\"form-control\">\n"
"          <button class=\"btn btn-primary\" id=\"uploadBtn\" onclick=\"uploadElf()\">Upload .elf</button>\n"
"        </div>\n"
"        <div id=\"uploadProg\" class=\"text-muted-g mt-2\"></div>\n"
"      </div>\n"
"    </div>\n"
"  </section>\n"
"</main>\n"
"<div id=\"toastBox\"></div>\n"
"<script>\n"
"let lastProviderKey='',curTab='cfg',curItems=[];\n"
"function esc(s){return String(s==null?'':s).replace(/[&<>\"']/g,m=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[m]));}\n"
"function toast(msg,ok=true){\n"
"  const el=document.createElement('div');\n"
"  el.className='alert py-2 px-3 mb-2 shadow '+(ok?'alert-success':'alert-danger');\n"
"  el.textContent=msg;\n"
"  document.getElementById('toastBox').appendChild(el);\n"
"  setTimeout(()=>el.remove(),2200);\n"
"}\n"
"function showTab(t){\n"
"  curTab=t;\n"
"  document.getElementById('paneCfg').classList.toggle('d-none',t!=='cfg');\n"
"  document.getElementById('paneApps').classList.toggle('d-none',t!=='apps');\n"
"  document.getElementById('tabCfgBtn').classList.toggle('active',t==='cfg');\n"
"  document.getElementById('tabAppsBtn').classList.toggle('active',t==='apps');\n"
"  if(t==='apps')loadApps();\n"
"}\n"
"async function api(path,opt){\n"
"  const r=await fetch(path,opt);\n"
"  const j=await r.json().catch(()=>({ok:false,error:r.statusText}));\n"
"  if(!r.ok)throw new Error(j.error||r.statusText);\n"
"  return j;\n"
"}\n"
"async function saveAll(){\n"
"  const btn=document.getElementById('saveAllBtn');\n"
"  if(btn)btn.disabled=true;\n"
"  try{\n"
"    const values={};\n"
"    for(const it of curItems){\n"
"      if(it.type==='action')continue;\n"
"      const el=document.getElementById('cfg_'+it.key);\n"
"      if(!el)continue;\n"
"      values[it.key]=(it.type==='bool')?String(el.checked):String(el.value);\n"
"    }\n"
"    await api('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({values})});\n"
"    toast('Settings saved');\n"
"  }catch(e){toast('Error: '+e.message,false);}\n"
"  finally{if(btn)btn.disabled=false;}\n"
"}\n"
"async function runAction(key){\n"
"  try{\n"
"    const r=await api('/api/action',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({key})});\n"
"    toast(r.message||'Done');\n"
"    setTimeout(pollStatus,350);\n"
"  }catch(e){toast('Error: '+e.message,false);}\n"
"}\n"
"function renderConfig(cfg){\n"
"  const root=document.getElementById('cfgRoot');\n"
"  curItems=(cfg&&cfg.active&&cfg.items)?cfg.items:[];\n"
"  if(!curItems.length){\n"
"    root.innerHTML='<div class=\"card\"><div class=\"card-body text-center py-5\">'+\n"
"      '<h5 class=\"mb-2\">No Active ELF Configuration</h5>'+\n"
"      '<p class=\"text-muted-g mb-3\">Launch an ELF app that exposes configuration items on your Tab5 or from the ELF Apps tab.</p>'+\n"
"      '<button class=\"btn btn-outline-primary btn-sm\" onclick=\"showTab(\\'apps\\')\">Browse ELF Apps</button>'+\n"
"      '</div></div>';\n"
"    return;\n"
"  }\n"
"  const groups=[];const map={};let hasEditable=false;\n"
"  for(const it of curItems){\n"
"    const g=it.group||'General';\n"
"    if(!map[g]){map[g]=[];groups.push(g);}\n"
"    map[g].push(it);\n"
"    if(it.type!=='action')hasEditable=true;\n"
"  }\n"
"  let html='<div class=\"d-flex justify-content-between align-items-center mb-3\">'+\n"
"    '<div><h4 class=\"mb-0\">'+esc(cfg.app_name||cfg.app_id)+'</h4>'+\n"
"    '<span class=\"text-muted-g\">v'+esc(cfg.app_version||'1.0')+' &middot; '+esc(cfg.app_id)+'</span></div>'+\n"
"    '<div class=\"d-flex gap-2\">'+\n"
"    '<button class=\"btn btn-sm btn-outline-secondary\" onclick=\"loadConfig(true)\">Reload</button>'+\n"
"    (hasEditable?'<button class=\"btn btn-sm btn-primary\" id=\"saveAllBtn\" onclick=\"saveAll()\">Save</button>':'')+\n"
"    '</div></div>';\n"
"  for(const g of groups){\n"
"    html+='<div class=\"card\"><div class=\"card-header\">'+esc(g)+'</div><div class=\"card-body\">';\n"
"    const actions=[];\n"
"    for(const it of map[g]){\n"
"      if(it.type==='action'){actions.push(it);continue;}\n"
"      const id='cfg_'+esc(it.key);\n"
"      html+='<div class=\"cfg-row row align-items-center g-2\"><div class=\"col-sm-5\">'+\n"
"        '<label class=\"form-label mb-0 fw-medium\" for=\"'+id+'\">'+esc(it.label)+'</label>'+\n"
"        (it.description?'<div class=\"text-muted-g\">'+esc(it.description)+'</div>':'')+\n"
"        '</div><div class=\"col-sm-7\">';\n"
"      if(it.type==='bool'){\n"
"        const chk=(it.value==='true'||it.value==='1')?' checked':'';\n"
"        html+='<div class=\"form-check form-switch d-flex justify-content-sm-end\">'+\n"
"          '<input class=\"form-check-input\" type=\"checkbox\" role=\"switch\" id=\"'+id+'\"'+chk+'></div>';\n"
"      }else if(it.type==='int'){\n"
"        const mn=(it.min!=null?it.min:0),mx=(it.max!=null?it.max:100),st=it.step||1,v=(it.value!=null?it.value:mn),u=it.unit||'';\n"
"        if(((mx-mn)/st)>500){\n"
"          html+='<input type=\"text\" inputmode=\"numeric\" class=\"form-control form-control-sm\" id=\"'+id+'\" value=\"'+esc(v)+'\" onkeydown=\"if(event.key===\\'Enter\\')saveAll()\">';\n"
"        }else{\n"
"          html+='<div class=\"d-flex align-items-center gap-3\">'+\n"
"            '<input type=\"range\" class=\"form-range flex-grow-1\" id=\"'+id+'\" min=\"'+mn+'\" max=\"'+mx+'\" step=\"'+st+'\" value=\"'+esc(v)+'\"'+\n"
"            ' oninput=\"document.getElementById(\\''+id+'_v\\').textContent=this.value+\\''+esc(u)+'\\'\">'+\n"
"            '<span class=\"badge text-bg-secondary\" style=\"min-width:4.2rem\" id=\"'+id+'_v\">'+esc(v)+esc(u)+'</span></div>';\n"
"        }\n"
"      }else if(it.type==='select'){\n"
"        const opts=(it.options||'').split('|');\n"
"        html+='<select class=\"form-select form-select-sm\" id=\"'+id+'\">';\n"
"        opts.forEach((o,idx)=>{const sel=(String(idx)===String(it.value)||o===it.value)?' selected':'';\n"
"          html+='<option value=\"'+idx+'\"'+sel+'>'+esc(o)+'</option>';});\n"
"        html+='</select>';\n"
"      }else{\n"
"        html+='<input type=\"text\" class=\"form-control form-control-sm\" id=\"'+id+'\" value=\"'+esc(it.value||'')+'\" onkeydown=\"if(event.key===\\'Enter\\')saveAll()\">';\n"
"      }\n"
"      html+='</div></div>';\n"
"    }\n"
"    if(actions.length){\n"
"      html+='<div class=\"cfg-row d-flex flex-wrap gap-2\">';\n"
"      for(const a of actions){\n"
"        const cls=(a.key.indexOf('quit')>=0||a.key.indexOf('reset')>=0)?'btn-outline-danger':'btn-outline-primary';\n"
"        html+='<button class=\"btn btn-sm '+cls+'\" onclick=\"runAction(\\''+esc(a.key)+'\\')\">'+esc(a.label)+'</button>';\n"
"      }\n"
"      html+='</div>';\n"
"    }\n"
"    html+='</div></div>';\n"
"  }\n"
"  root.innerHTML=html;\n"
"}\n"
"async function loadConfig(force=false){\n"
"  try{const cfg=await api('/api/config');renderConfig(cfg);}catch(e){toast(e.message,false);}\n"
"}\n"
"async function loadApps(){\n"
"  const box=document.getElementById('appsList');\n"
"  try{\n"
"    const r=await api('/api/apps');\n"
"    if(!r.apps||!r.apps.length){box.innerHTML='<div class=\"text-muted-g py-2\">No .elf apps found in /sdcard/Gadget3000/apps</div>';return;}\n"
"    box.innerHTML=r.apps.map(a=>'<div class=\"list-group-item bg-transparent text-light d-flex justify-content-between align-items-center px-0\">'+\n"
"      '<div><div class=\"fw-medium\">'+esc(a.display_name||a.name)+(a.version?' <span class=\"badge text-bg-secondary ms-1\">v'+esc(a.version)+'</span>':'')+'</div>'+\n"
"      '<div class=\"text-muted-g\">'+esc(a.name)+' &middot; '+Math.round(a.size/1024)+' KB</div></div>'+\n"
"      '<button class=\"btn btn-sm btn-primary\" onclick=\"launchElf(\\''+esc(a.name)+'\\')\">Launch</button></div>').join('');\n"
"  }catch(e){box.innerHTML='<div class=\"text-danger\">'+esc(e.message)+'</div>';}\n"
"}\n"
"async function launchElf(name){\n"
"  try{\n"
"    await api('/api/apps/launch?name='+encodeURIComponent(name),{method:'POST'});\n"
"    toast('Launching '+name);\n"
"    showTab('cfg');\n"
"    setTimeout(pollStatus,900);\n"
"  }catch(e){toast(e.message,false);}\n"
"}\n"
"async function uploadElf(){\n"
"  const inp=document.getElementById('elfFile');\n"
"  const prog=document.getElementById('uploadProg');\n"
"  if(!inp.files||!inp.files[0]){toast('Select a .elf file first',false);return;}\n"
"  const f=inp.files[0];\n"
"  document.getElementById('uploadBtn').disabled=true;\n"
"  prog.textContent='Uploading '+f.name+' ('+Math.round(f.size/1024)+' KB)...';\n"
"  try{\n"
"    const r=await fetch('/api/apps/upload?name='+encodeURIComponent(f.name),{method:'PUT',body:f});\n"
"    const j=await r.json().catch(()=>({}));\n"
"    if(!r.ok)throw new Error(j.error||r.statusText);\n"
"    prog.textContent='Uploaded '+f.name;\n"
"    toast('Uploaded '+f.name);\n"
"    loadApps();\n"
"  }catch(e){prog.textContent='Upload failed: '+e.message;toast(e.message,false);}\n"
"  finally{document.getElementById('uploadBtn').disabled=false;}\n"
"}\n"
"async function pollStatus(){\n"
"  try{\n"
"    const st=await api('/api/status');\n"
"    document.getElementById('navApp').textContent=st.has_config?(st.config_app_name||st.config_app_id):st.active_app;\n"
"    document.getElementById('navBat').textContent=st.battery_present?(st.battery_pct+'%'+(st.charging?' CHG':'')):'USB';\n"
"    const key=(st.has_config?(st.config_app_id+':'+st.config_item_count):'none');\n"
"    if(key!==lastProviderKey){lastProviderKey=key;loadConfig();}\n"
"  }catch(_){}\n"
"}\n"
"pollStatus();setInterval(pollStatus,3000);\n"
"</script>\n"
"</body>\n"
"</html>\n";

/* ==================== HTTP HANDLERS ==================== */
static esp_err_t handle_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, k_index_html, sizeof(k_index_html) - 1);
}

static esp_err_t handle_status(httpd_req_t *req)
{
    g3k_state_lock();
    g3k_battery_state_t bat = g3k_state_get()->battery;
    g3k_state_unlock();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device", G3K_APP_NAME);
    cJSON_AddStringToObject(root, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(root, "active_app", app_id_label(ui_shell_current_app()));
    cJSON_AddBoolToObject(root, "battery_present", bat.present);
    cJSON_AddNumberToObject(root, "battery_pct", bat.percent);
    cJSON_AddBoolToObject(root, "charging", bat.charging);
    cJSON_AddBoolToObject(root, "sd_mounted", hal_sdcard_is_mounted());
    cJSON_AddNumberToObject(root, "free_psram_kb",
                            (double)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    cJSON_AddBoolToObject(root, "has_config", s_has_provider);
    if (s_has_provider) {
        cJSON_AddStringToObject(root, "config_app_id", s_provider.app_id ? s_provider.app_id : "");
        cJSON_AddStringToObject(root, "config_app_name", s_provider.app_name ? s_provider.app_name : "");
        cJSON_AddStringToObject(root, "config_app_version", s_provider.app_version ? s_provider.app_version : "");
        cJSON_AddNumberToObject(root, "config_item_count", (double)s_provider.item_count);
    }
    xSemaphoreGive(s_cfg_mtx);

    esp_err_t err = send_json(req, "200 OK", root);
    cJSON_Delete(root);
    return err;
}

static esp_err_t handle_get_config(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);

    cJSON_AddBoolToObject(root, "active", s_has_provider);
    cJSON *arr = cJSON_AddArrayToObject(root, "items");
    if (s_has_provider) {
        cJSON_AddStringToObject(root, "app_id", s_provider.app_id ? s_provider.app_id : "");
        cJSON_AddStringToObject(root, "app_name", s_provider.app_name ? s_provider.app_name : "");
        cJSON_AddStringToObject(root, "app_version", s_provider.app_version ? s_provider.app_version : "");

        for (size_t i = 0; i < s_provider.item_count; i++) {
            const g3k_cfg_item_t *it = &s_provider.items[i];
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "key", it->key ? it->key : "");
            cJSON_AddStringToObject(o, "label", it->label ? it->label : "");
            cJSON_AddStringToObject(o, "group", it->group ? it->group : "General");
            if (it->description) cJSON_AddStringToObject(o, "description", it->description);
            cJSON_AddStringToObject(o, "type", cfg_type_str(it->type));
            if (it->type == G3K_CFG_INT) {
                cJSON_AddNumberToObject(o, "min", it->min_val);
                cJSON_AddNumberToObject(o, "max", it->max_val);
                cJSON_AddNumberToObject(o, "step", it->step > 0 ? it->step : 1);
                if (it->unit) cJSON_AddStringToObject(o, "unit", it->unit);
            } else if (it->type == G3K_CFG_SELECT && it->options) {
                cJSON_AddStringToObject(o, "options", it->options);
            }
            if (it->type != G3K_CFG_ACTION && s_provider.get_value && it->key) {
                char vbuf[128] = {0};
                if (s_provider.get_value(it->key, vbuf, sizeof(vbuf), s_provider.ctx)) {
                    cJSON_AddStringToObject(o, "value", vbuf);
                }
            }
            cJSON_AddItemToArray(arr, o);
        }
    }

    xSemaphoreGive(s_cfg_mtx);
    esp_err_t err = send_json(req, "200 OK", root);
    cJSON_Delete(root);
    return err;
}

static esp_err_t handle_post_config(httpd_req_t *req)
{
    char *body = read_req_body(req, 4096);
    if (!body) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Empty or oversized request body");
        esp_err_t r = send_json(req, "400 Bad Request", e);
        cJSON_Delete(e);
        return r;
    }

    cJSON *in = cJSON_Parse(body);
    free(body);
    if (!in || !cJSON_IsObject(in)) {
        if (in) cJSON_Delete(in);
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Invalid JSON");
        esp_err_t r = send_json(req, "400 Bad Request", e);
        cJSON_Delete(e);
        return r;
    }

    bool ok = false;
    const char *err_msg = NULL;

    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    if (!s_has_provider || !s_provider.set_value) {
        err_msg = "No active configurable app";
    } else {
        cJSON *k = cJSON_GetObjectItem(in, "key");
        cJSON *v = cJSON_GetObjectItem(in, "value");
        cJSON *vals = cJSON_GetObjectItem(in, "values");
        if (cJSON_IsString(k) && k->valuestring && v) {
            char vbuf[128] = {0};
            if (cJSON_IsString(v) && v->valuestring) {
                snprintf(vbuf, sizeof(vbuf), "%s", v->valuestring);
            } else if (cJSON_IsBool(v)) {
                snprintf(vbuf, sizeof(vbuf), "%s", cJSON_IsTrue(v) ? "true" : "false");
            } else if (cJSON_IsNumber(v)) {
                snprintf(vbuf, sizeof(vbuf), "%ld", (long)v->valueint);
            }
            ok = s_provider.set_value(k->valuestring, vbuf, s_provider.ctx);
            if (!ok) err_msg = "Rejected by app";
        } else if (cJSON_IsObject(vals)) {
            ok = true;
            cJSON *child = NULL;
            cJSON_ArrayForEach(child, vals) {
                if (!child->string) continue;
                char vbuf[128] = {0};
                if (cJSON_IsString(child) && child->valuestring) snprintf(vbuf, sizeof(vbuf), "%s", child->valuestring);
                else if (cJSON_IsBool(child))                    snprintf(vbuf, sizeof(vbuf), "%s", cJSON_IsTrue(child) ? "true" : "false");
                else if (cJSON_IsNumber(child))                  snprintf(vbuf, sizeof(vbuf), "%ld", (long)child->valueint);
                if (!s_provider.set_value(child->string, vbuf, s_provider.ctx)) {
                    ok = false;
                    err_msg = "One or more values rejected";
                }
            }
        } else {
            err_msg = "Missing key/value";
        }
    }
    xSemaphoreGive(s_cfg_mtx);
    cJSON_Delete(in);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", ok);
    if (!ok && err_msg) cJSON_AddStringToObject(resp, "error", err_msg);
    esp_err_t err = send_json(req, ok ? "200 OK" : "400 Bad Request", resp);
    cJSON_Delete(resp);
    return err;
}

static esp_err_t handle_post_action(httpd_req_t *req)
{
    char *body = read_req_body(req, 1024);
    if (!body) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Empty request");
        esp_err_t r = send_json(req, "400 Bad Request", e);
        cJSON_Delete(e);
        return r;
    }
    cJSON *in = cJSON_Parse(body);
    free(body);
    cJSON *k = in ? cJSON_GetObjectItem(in, "key") : NULL;
    if (!cJSON_IsString(k) || !k->valuestring) {
        if (in) cJSON_Delete(in);
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Missing action key");
        esp_err_t r = send_json(req, "400 Bad Request", e);
        cJSON_Delete(e);
        return r;
    }

    char msg[128] = "OK";
    bool ok = false;
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    if (s_has_provider && s_provider.on_action) {
        ok = s_provider.on_action(k->valuestring, msg, sizeof(msg), s_provider.ctx);
    } else {
        snprintf(msg, sizeof(msg), "No active action handler");
    }
    xSemaphoreGive(s_cfg_mtx);
    cJSON_Delete(in);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", ok);
    cJSON_AddStringToObject(resp, ok ? "message" : "error", msg);
    esp_err_t err = send_json(req, ok ? "200 OK" : "400 Bad Request", resp);
    cJSON_Delete(resp);
    return err;
}

static esp_err_t handle_list_apps(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "apps");
    if (hal_sdcard_is_mounted()) {
        DIR *d = opendir(G3K_DIR_APPS);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (!valid_elf_name(ent->d_name)) continue;
                char path[320];
                snprintf(path, sizeof(path), "%s/%.120s", G3K_DIR_APPS, ent->d_name);
                struct stat st = {0};
                if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                    cJSON *o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "name", ent->d_name);
                    cJSON_AddNumberToObject(o, "size", (double)st.st_size);
                    g3k_elf_meta_t meta;
                    if (app_elf_read_meta(path, &meta)) {
                        cJSON_AddStringToObject(o, "display_name", meta.name);
                        if (meta.version[0]) cJSON_AddStringToObject(o, "version", meta.version);
                    }
                    cJSON_AddItemToArray(arr, o);
                }
            }
            closedir(d);
        }
    }
    esp_err_t err = send_json(req, "200 OK", root);
    cJSON_Delete(root);
    return err;
}

static esp_err_t handle_launch_app(httpd_req_t *req)
{
    char name[100] = {0};
    if (!get_query_param(req, "name", name, sizeof(name)) || !valid_elf_name(name)) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Invalid ELF filename");
        esp_err_t r = send_json(req, "400 Bad Request", e);
        cJSON_Delete(e);
        return r;
    }
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", G3K_DIR_APPS, name);
    struct stat st = {0};
    if (!hal_sdcard_is_mounted() || stat(path, &st) != 0) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "ELF file not found on SD");
        esp_err_t r = send_json(req, "404 Not Found", e);
        cJSON_Delete(e);
        return r;
    }

    if (bsp_display_lock(500)) {
        bool accepted = ui_shell_open_elf_app(path);
        bsp_display_unlock();
        if (!accepted) {
            cJSON *e = cJSON_CreateObject();
            cJSON_AddBoolToObject(e, "ok", false);
            cJSON_AddStringToObject(e, "error", "Launch blocked. Save or close the current document.");
            esp_err_t r = send_json(req, "409 Conflict", e);
            cJSON_Delete(e);
            return r;
        }
    } else {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Display busy");
        esp_err_t r = send_json(req, "503 Service Unavailable", e);
        cJSON_Delete(e);
        return r;
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "path", path);
    esp_err_t err = send_json(req, "200 OK", resp);
    cJSON_Delete(resp);
    return err;
}

static bool valid_app_upload_relpath(const char *s)
{
    if (!s || !*s || s[0] == '.' || s[0] == '/') return false;
    if (strstr(s, "..") || strchr(s, '\\')) return false;
    int slashes = 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '/') {
            slashes++;
            if (slashes > 1 || p[1] == '\0' || p[1] == '.' || p[1] == '/') return false;
            continue;
        }
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
    }
    if (slashes == 0) return valid_elf_name(s);
    return strlen(s) < 96;
}

static esp_err_t handle_upload_app(httpd_req_t *req)
{
    char name[100] = {0};
    if (!get_query_param(req, "name", name, sizeof(name)) || !valid_app_upload_relpath(name)) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Invalid upload filename (use <app>.elf or <app>/<asset>)");
        esp_err_t r = send_json(req, "400 Bad Request", e);
        cJSON_Delete(e);
        return r;
    }
    if (!hal_sdcard_is_mounted() || req->content_len == 0 || req->content_len > 12 * 1024 * 1024) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "SD not mounted or invalid size");
        esp_err_t r = send_json(req, "400 Bad Request", e);
        cJSON_Delete(e);
        return r;
    }

    mkdir(G3K_DIR_APPS, 0775);
    const char *slash = strchr(name, '/');
    if (slash) {
        char sub[256];
        snprintf(sub, sizeof(sub), "%s/%.*s", G3K_DIR_APPS, (int)(slash - name), name);
        mkdir(sub, 0775);
    }
    char dst[256], tmp[272];
    snprintf(dst, sizeof(dst), "%s/%s", G3K_DIR_APPS, name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);

    FILE *f = fopen(tmp, "wb");
    if (!f) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Failed to open SD file");
        esp_err_t r = send_json(req, "500 Internal Server Error", e);
        cJSON_Delete(e);
        return r;
    }

    size_t bsz = 16384;
    uint8_t *buf = heap_caps_malloc(bsz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        bsz = 4096;
        buf = malloc(bsz);
    }
    if (!buf) {
        fclose(f);
        unlink(tmp);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    size_t rem = req->content_len;
    bool ok = true;
    while (rem > 0) {
        size_t chunk = rem < bsz ? rem : bsz;
        int r = httpd_req_recv(req, (char *)buf, chunk);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ok = false;
            break;
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
            ok = false;
            break;
        }
        rem -= (size_t)r;
    }
    free(buf);
    if (ok) {
        if (fflush(f) != 0 || fsync(fileno(f)) != 0) ok = false;
    }
    if (fclose(f) != 0) ok = false;

    if (ok) {
        unlink(dst);
        if (rename(tmp, dst) != 0) ok = false;
    }
    if (!ok) {
        unlink(tmp);
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Write failed");
        esp_err_t r = send_json(req, "500 Internal Server Error", e);
        cJSON_Delete(e);
        return r;
    }

    ESP_LOGI(TAG, "Uploaded ELF app %s (%u bytes)", dst, (unsigned)req->content_len);
    g3k_nextcloud_notify_dirty();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "path", dst);
    cJSON_AddNumberToObject(resp, "size", (double)req->content_len);
    esp_err_t err = send_json(req, "200 OK", resp);
    cJSON_Delete(resp);
    return err;
}

static esp_err_t handle_delete_app(httpd_req_t *req)
{
    char name[100] = {0};
    if (!get_query_param(req, "name", name, sizeof(name)) || !valid_elf_name(name)) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Invalid ELF filename");
        esp_err_t r = send_json(req, "400 Bad Request", e);
        cJSON_Delete(e);
        return r;
    }
    if (!hal_sdcard_is_mounted()) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "SD not mounted");
        esp_err_t r = send_json(req, "503 Service Unavailable", e);
        cJSON_Delete(e);
        return r;
    }

    char path[256];
    snprintf(path, sizeof(path), "%s/%s", G3K_DIR_APPS, name);
    bool removed = (unlink(path) == 0);
    if (!removed) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", false);
        cJSON_AddStringToObject(e, "error", "Failed to delete ELF file");
        esp_err_t r = send_json(req, "404 Not Found", e);
        cJSON_Delete(e);
        return r;
    }

    ESP_LOGI(TAG, "Deleted ELF app %s", path);
    g3k_nextcloud_notify_dirty();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "deleted", name);
    esp_err_t err = send_json(req, "200 OK", resp);
    cJSON_Delete(resp);
    return err;
}

esp_err_t g3k_httpd_start(void)
{
    if (s_server) return ESP_OK;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port      = 80;
    cfg.stack_size       = 8192;
    cfg.max_uri_handlers = 12;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to start HTTP :80 server (%s)", esp_err_to_name(err));
        return err;
    }

    static const httpd_uri_t uris[] = {
        { "/",                HTTP_GET,  handle_index,       NULL },
        { "/api/status",      HTTP_GET,  handle_status,      NULL },
        { "/api/config",      HTTP_GET,  handle_get_config,  NULL },
        { "/api/config",      HTTP_POST, handle_post_config, NULL },
        { "/api/action",      HTTP_POST, handle_post_action, NULL },
        { "/api/apps",        HTTP_GET,    handle_list_apps,   NULL },
        { "/api/apps",        HTTP_DELETE, handle_delete_app,  NULL },
        { "/api/apps/launch", HTTP_POST,   handle_launch_app,  NULL },
        { "/api/apps/upload", HTTP_PUT,  handle_upload_app,  NULL },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }

    ESP_LOGI(TAG, "Gadget3000 HTTP :80 config server started");
    return ESP_OK;
}

void g3k_httpd_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}

bool g3k_httpd_is_running(void)
{
    return s_server != NULL;
}
#endif /* CONFIG_G3K_WEB_PORTAL */

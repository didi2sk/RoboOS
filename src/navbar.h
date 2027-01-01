/* 0.186: ONE navigation bar for every web page (const string, adjacent literals: "...<body>" NAVBAR "<h1>...").
 * Add a page here when a new one appears. The page you are on is marked by the script (class "here"). */
#define NAVBAR \
"<style>#nav{font:14px system-ui,sans-serif;padding:2px 0 8px;margin:0 0 10px;border-bottom:1px solid #2a3440}" \
"#nav a{color:#7cf;text-decoration:none;margin-right:12px;white-space:nowrap;display:inline-block;padding:2px 0}" \
"#nav a.here{color:#fff;font-weight:700}#nav a:hover{text-decoration:underline}</style>" \
"<div id=\"nav\"><a href=\"/\">&larr; Home</a><a href=\"/status\">Status</a><a href=\"/alarm\">Alarm</a><a href=\"/lock\">Lock</a>" \
"<a href=\"/camera\">Camera</a><a href=\"/ambient\">Ambilight</a><a href=\"/door\">Door</a><a href=\"/pins\">Pins</a><a href=\"/hue\">Hue</a><a href=\"/pca\">PCA</a><a href=\"/sms\">SMS</a><a href=\"/modem\">Modem</a>" \
"<a href=\"/files\">Files</a><a href=\"/term\">Terminal</a><a href=\"/update\">Update</a></div>" \
"<script>for(var a of document.querySelectorAll('#nav a'))if(a.pathname==location.pathname)a.className='here'</script>"

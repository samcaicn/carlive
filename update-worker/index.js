// Zleap 壳 APK 热更新代理（独立 Pages Worker，照搬 zhibo/mobile 的 updateProxy 模式）。
// 服务端只做两件事：用只读 GITHUB_TOKEN 查仓库 Actions artifacts 里的 zleap-shell-*；
// 把下载信息回给客户端（大陆设备直连 GitHub 下载困难）。token 只在服务端。
//
// 版本口径 = artifact 名尾号 = CI 注入的 versionCode（100 + run_number）。
export default {
  async fetch(request) {
    const url = new URL(request.url);

    if (url.pathname === '/health') {
      return json({ ok: true });
    }

    if (url.pathname === '/api/update-android') {
      try {
        const target = await latestArtifact();
        const versionCode = versionOf(target.name);
        if (!versionCode) return json({ ok: false, error: 'bad_version_name' }, 500);
        return json({
          ok: true,
          version_code: versionCode,
          version: target.updated_at,
          artifact: target.name,
          artifact_id: target.id,
          size_in_bytes: target.size_in_bytes,
          download_proxy: url.origin + '/api/update-android/download',
        });
      } catch (e) {
        return json({ ok: false, error: e.message || String(e) }, 502);
      }
    }

    if (url.pathname === '/api/update-android/download') {
      try {
        const target = await latestArtifact();
        // 走 GitHub API 的 artifact zip 端点（token 只在服务端，直链签名会过期不用）
        const dl = `https://api.github.com/repos/${OWNER}/${REPO}/actions/artifacts/${target.id}/zip`;
        return fetch(dl, {
          headers: {
            Authorization: `Bearer ${(env.GITHUB_TOKEN || '').trim()}`,
            Accept: 'application/vnd.github+json',
            'user-agent': UA,
          },
        });
      } catch (e) {
        return json({ ok: false, error: e.message || String(e) }, 502);
      }
    }

    return new Response('Not Found', { status: 404 });
  },
};

const ARTIFACT_PREFIX = 'zleap-shell-';
const OWNER = 'ZleapOS';
const REPO = 'zleap-apk';
const UA = 'Mozilla/5.0 (Linux; Android 13) AppleWebKit/537.36 Mobile Safari/537.36';

function json(obj, status = 200) {
  return new Response(JSON.stringify(obj), {
    status,
    headers: {
      'content-type': 'application/json; charset=utf-8',
      'access-control-allow-origin': '*',
      'cache-control': 'no-store',
    },
  });
}

/** 列出未过期且匹配 zleap-shell-* 的 artifact，按更新时间倒序取最新。 */
async function latestArtifact() {
  const token = (env.GITHUB_TOKEN || '').trim();
  if (!token) throw Object.assign(new Error('github_token_missing'), { code: 503 });
  const r = await fetch(`https://api.github.com/repos/${OWNER}/${REPO}/actions/artifacts?per_page=100`, {
    headers: {
      Authorization: `Bearer ${token}`,
      Accept: 'application/vnd.github+json',
      'user-agent': UA,
    },
  });
  if (!r.ok) throw Object.assign(new Error(`github_api_error_${r.status}`), { code: 502 });
  const data = await r.json();
  const arts = (data.artifacts || [])
    .filter((a) => a.name.match(/^zleap-shell-\d+$/) && a.expired === false)
    .sort((a, b) => new Date(b.updated_at) - new Date(a.updated_at));
  if (!arts.length) throw Object.assign(new Error('no_artifact'), { code: 404 });
  return arts[0];
}

/** artifact 名尾号 = versionCode。 */
function versionOf(name) {
  const m = name.match(/^zleap-shell-(\d+)$/);
  return m ? parseInt(m[1], 10) : 0;
}
/**
 * 系统校时（root 版）时间源与桥接写入。
 *
 * 与旧版 watch-timesync 的区别：旧版只能把 offset 缓存起来"假装"校时，
 * 本版把真实 epoch 秒写进 internal://files/timesync.req，
 * 由 Canopus 原生模块调用 NuttX clock_settime 真正修改系统时钟。
 *
 * internal://files/timesync.req 在 Vela 上实际落盘于
 *   /data/quickapp/files/com.timesync.root/timesync.req
 * 模块以 root 权限读取该文件（见 timesync.c 的 REQ_PATH_QUICKAPP）。
 */
import fetch from '@system.fetch'
import file from '@system.file'

const REQ_URI = 'internal://files/timesync.req'
const MIN_VALID_MS = 1700000000000 // 2023-11-14
const MAX_VALID_MS = 2100000000000 // 2036-07

const MONTHS = {
  Jan: 0, Feb: 1, Mar: 2, Apr: 3, May: 4, Jun: 5,
  Jul: 6, Aug: 7, Sep: 8, Oct: 9, Nov: 10, Dec: 11
}

// 全部纯 HTTP：系统时间不对时 HTTPS 证书校验会失败，必须先走 HTTP。
const SOURCES = [
  {
    id: 'taobao', name: '淘宝',
    url: 'http://api.m.taobao.com/rest/api3.do?api=mtop.common.getTimestamp',
    parse: extractTaobao
  },
  {
    id: 'suning', name: '苏宁',
    url: 'http://quan.suning.com/getSysTime.do',
    parse: extractSuning
  },
  { id: 'qq', name: 'QQ', url: 'http://www.qq.com/', parse: null }
]

function extractTaobao(res) {
  try {
    let body = res.data
    if (typeof body === 'string') body = JSON.parse(body)
    if (body && body.data && body.data.t) {
      const ms = Number(body.data.t)
      if (isFinite(ms) && ms > 0) return ms
    }
  } catch (e) {
    console.warn('timesync-root: taobao parse fail')
  }
  return null
}

function extractSuning(res) {
  try {
    let body = res.data
    if (typeof body === 'string') body = JSON.parse(body)
    if (body && body.sysTime2) return parseCST(body.sysTime2)
  } catch (e) {
    console.warn('timesync-root: suning parse fail')
  }
  return null
}

/** "2026-12-27 10:30:00"（北京时间）→ epoch 毫秒 */
function parseCST(s) {
  const m = /^(\d{4})-(\d{1,2})-(\d{1,2})[ T](\d{1,2}):(\d{1,2}):(\d{1,2})/.exec(String(s))
  if (!m) return null
  const ms = Date.UTC(+m[1], +m[2] - 1, +m[3], +m[4], +m[5], +m[6]) - 8 * 3600 * 1000
  return isFinite(ms) ? ms : null
}

/** "Sun, 27 Dec 2026 02:30:00 GMT" → epoch 毫秒 */
function parseHttpDate(str) {
  const m = /^[A-Za-z]{3},\s+(\d{1,2})\s+([A-Za-z]{3})\s+(\d{4})\s+(\d{2}):(\d{2}):(\d{2})/.exec(String(str))
  if (!m) return null
  const month = MONTHS[m[2]]
  if (month === undefined) return null
  const ms = Date.UTC(+m[3], month, +m[1], +m[4], +m[5], +m[6])
  return isFinite(ms) ? ms : null
}

function serverMsFromResponse(source, res) {
  let ms = null
  let name = source.name
  if (source.parse) ms = source.parse(res)
  if (ms === null && res.headers) {
    const h = res.headers
    const d = h.Date || h.date
    if (d) {
      ms = parseHttpDate(d)
      if (ms !== null) name = name + '(Date头)'
    }
  }
  return { ms, name }
}

function requestOnce(url, timeoutMs) {
  return new Promise(function (resolve, reject) {
    let settled = false
    const timer = setTimeout(function () {
      if (!settled) {
        settled = true
        reject({ code: 'TIMEOUT', data: url })
      }
    }, timeoutMs)
    fetch.fetch({
      url: url,
      method: 'GET',
      responseType: 'text',
      header: { 'Cache-Control': 'no-cache', 'Pragma': 'no-cache' },
      success: function (res) {
        if (settled) return
        settled = true
        clearTimeout(timer)
        resolve(res)
      },
      fail: function (data, code) {
        if (settled) return
        settled = true
        clearTimeout(timer)
        reject({ code: code, data: data })
      }
    })
  })
}

/**
 * 取真实时间：按优先级逐个尝试，返回 { ms, source }。
 * ms 是服务端绝对时间戳（epoch 毫秒），不依赖本地时钟。
 */
export function fetchRealTime(timeoutMs) {
  if (!timeoutMs) timeoutMs = 8000
  return new Promise(function (resolve, reject) {
    const attempt = function (i) {
      if (i >= SOURCES.length) {
        reject({ code: 'ALL_FAILED' })
        return
      }
      const src = SOURCES[i]
      requestOnce(src.url, timeoutMs).then(function (res) {
        const r = serverMsFromResponse(src, res)
        if (r.ms !== null && r.ms >= MIN_VALID_MS && r.ms <= MAX_VALID_MS) {
          resolve({ ms: r.ms, source: r.name })
        } else {
          attempt(i + 1)
        }
      }, function () {
        attempt(i + 1)
      })
    }
    attempt(0)
  })
}

/** 把 epoch 秒写入桥接文件，供 Canopus 模块读取 */
export function writeBridge(ms) {
  const epoch = Math.floor(ms / 1000)
  return new Promise(function (resolve, reject) {
    file.writeText({
      uri: REQ_URI,
      text: String(epoch),
      encoding: 'UTF-8',
      append: false,
      success: function () {
        resolve(epoch)
      },
      fail: function (data, code) {
        reject({ code: code, data: data })
      }
    })
  })
}

/** 一步完成：联网取时间 + 写桥接文件 */
export function syncAndPush(timeoutMs) {
  return fetchRealTime(timeoutMs).then(function (r) {
    return writeBridge(r.ms).then(function (epoch) {
      return { ms: r.ms, epoch: epoch, source: r.source }
    })
  })
}

export function formatMs(ms) {
  const d = new Date(ms)
  const p = function (n) { return n < 10 ? '0' + n : String(n) }
  return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' ' +
    p(d.getHours()) + ':' + p(d.getMinutes()) + ':' + p(d.getSeconds())
}

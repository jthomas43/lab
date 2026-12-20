// One side of a hyperbeam transfer, for tests/hyperbeam.py.
//
//   node beam.js recv HYPERBEAM_DIR KEY          announce, count what arrives
//   node beam.js send HYPERBEAM_DIR KEY BYTES    connect, send BYTES of random data
//
// Prints one JSON object per line on stdout: {"event": ..., "t": unix ms, ...}.
//
// Also runs under Bare (`bare beam.js ...`, given absolute paths), where there
// is no process object, there are no built-in modules, and on Android
// console.log does not go to stdout. What it needs it loads from HYPERBEAM_DIR.
const bare = typeof Bare !== 'undefined'
const [mode, dirArg, key, bytesArg] = (bare ? Bare.argv : process.argv).slice(2)
const dir = bare ? dirArg : require('path').resolve(dirArg)
const exit = bare ? (code) => Bare.exit(code) : (code) => process.exit(code)
const print = bare
  ? (line) => require(dir + '/node_modules/bare-fs').writeSync(1, line + '\n')
  : (line) => console.log(line)

function log (event, extra) {
  print(JSON.stringify({ event, t: Date.now(), ...extra }))
}

if (bare) {
  Bare.on('uncaughtException', (err) => {
    log('error', { message: String((err && err.stack) || err) })
    exit(1)
  })
}

const Hyperbeam = require(dir)
const sodium = require(dir + '/node_modules/sodium-universal')
const total = Number(bytesArg || 0)

function quit (code) {
  // Give the DHT node a moment to close cleanly, but never hang on it.
  setTimeout(() => exit(code), 3000).unref()
  beam.once('close', () => exit(code))
  beam.destroy()
}

const beam = new Hyperbeam(key, { announce: mode === 'recv' })

let finished = false // our part is done: a reset while closing down is not a failure

beam.on('error', (err) => {
  if (finished) exit(0)
  log('error', { message: err.message })
  exit(1)
})

beam.on('remote-address', ({ host, port }) => log(mode === 'recv' ? 'listening' : 'joined', { host, port }))

beam.on('connected', () => {
  // Where the encrypted stream actually goes: a LAN address, a public one, or a relay.
  let peer = null
  try {
    const raw = beam._out.rawStream
    peer = { host: raw.remoteHost, port: raw.remotePort }
  } catch {}
  log('connected', { peer })
  if (mode === 'send') send()
})

if (mode === 'recv') {
  let bytes = 0
  let first = 0
  beam.on('data', (data) => {
    if (!first) first = Date.now()
    bytes += data.length
  })
  beam.on('end', () => {
    const now = Date.now()
    log('done', { bytes, first_byte_at: first, seconds: first ? (now - first) / 1000 : 0 })
    finished = true
    // End our side and let the sender see that before the connection goes away.
    beam.end()
    setTimeout(() => quit(0), 1000)
  })
} else {
  beam.resume() // nothing comes back, but the stream only opens once it is in use
  beam.on('end', () => quit(0))
}

function send () {
  const chunk = Buffer.alloc(65536)
  sodium.randombytes_buf(chunk)
  const start = Date.now()
  let sent = 0

  beam.on('finish', () => {
    log('done', { bytes: sent, seconds: (Date.now() - start) / 1000 })
    finished = true
    setTimeout(() => quit(0), 5000).unref() // in case the other side never ends
  })
  pump()

  function pump () {
    while (sent < total) {
      const size = Math.min(chunk.length, total - sent)
      sent += size
      if (beam.write(size === chunk.length ? chunk : chunk.subarray(0, size)) === false) {
        beam.once('drain', pump)
        return
      }
    }
    beam.end()
  }
}

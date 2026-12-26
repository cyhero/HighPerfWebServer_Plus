
wrk.headers["Connection"] = "close"

done = function(summary, latency, requests)
  io.write(string.format("LAT_JSON:{\"p50_us\":%.2f,\"p90_us\":%.2f,\"p95_us\":%.2f,\"p99_us\":%.2f,\"max_us\":%.2f,\"requests\":%d,\"duration_us\":%d,\"bytes\":%d,\"err_connect\":%d,\"err_read\":%d,\"err_write\":%d,\"err_status\":%d,\"err_timeout\":%d}\n",
    latency:percentile(50.0),
    latency:percentile(90.0),
    latency:percentile(95.0),
    latency:percentile(99.0),
    latency.max,
    summary.requests,
    summary.duration,
    summary.bytes,
    summary.errors.connect,
    summary.errors.read,
    summary.errors.write,
    summary.errors.status,
    summary.errors.timeout))
end

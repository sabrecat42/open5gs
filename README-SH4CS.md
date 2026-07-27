# Open5GS SH4CS Integration

This fork adds the Open5GS runtime behavior required by the SH4CS deployment.
The maintained extension is intentionally limited to reloading log levels
without restarting a Network Function (NF).

## Runtime Log-Level Reload

Open5GS already handles `SIGHUP` by rotating log files. This fork also reads
`logger.level` and `logger.domain` from the active NF configuration and applies
them to the running process.

The reload parses a temporary YAML document. The process-wide Open5GS
configuration remains unchanged, so existing NF configuration pointers and
state stay valid.

Example configuration:

```yaml
logger:
  level: info
  domain: amf
  file:
    path: /var/log/open5gs/amf.log
```

After changing `logger.level`, send `SIGHUP` to the NF process:

```bash
kill -HUP 1
```

Successful application is reported in the NF log:

```text
SIGHUP received
LOG-LEVEL (reloaded): 'debug'
LOG-DOMAIN (reloaded): 'amf'
```

Supported levels are the Open5GS levels `none`, `fatal`, `error`, `warn`,
`info`, `debug`, and `trace`.

Only `logger.level` and `logger.domain` are reloaded. Log paths, timestamps,
and NF protocol configuration remain startup configuration.

## Kubernetes and SH4CS Flow

The Open5GS source implements only the signal-side reload. The surrounding
control flow belongs to the deployment and SH4CS repositories:

1. The lymphocyte patches `logger.level` in the AMF ConfigMap with its
   `k8s_patch_configmap_yaml` action.
2. Kubernetes projects the updated ConfigMap into the AMF container.
3. The lymphocyte sends `SIGHUP` to PID 1 with `k8s_exec_signal`.
4. Open5GS reads and applies the new level.

The lymphocyte Kubernetes client, ServiceAccount/RBAC, shared AMF log volume,
Fluent Bit sidecar, log parser, and taxonomy rules are configured in
`open5gs-k8s-resources` and `sh4cs`. They are outside this source fork.

## Verification

In the deployed AMF pod:

```bash
kubectl -n <namespace> exec <amf-pod> -c amf -- \
  grep -A3 '^logger:' /open5gs/config-map/amf.yaml

kubectl -n <namespace> exec <amf-pod> -c amf -- kill -HUP 1

kubectl -n <namespace> logs <amf-pod> -c amf --since=2m | \
  grep -E 'SIGHUP received|LOG-(LEVEL|DOMAIN) .*reloaded'
```

Generate traffic after switching to `debug` and confirm that debug records
appear in the shared AMF log consumed by Fluent Bit.

## Branch Scope

- `main`: upstream Open5GS v2.7.7 baseline.
- `logging-runtime-reconfig`: maintained SH4CS runtime log-level support.
- `faulty-amf-software-rot`: experiment-only AMF degradation injector built on
  top of the logging branch.

The fault injector is kept separate from the maintained deployment image.

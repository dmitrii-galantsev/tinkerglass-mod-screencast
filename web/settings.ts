// Screen Cast's network defaults (mod.json `config`), for `tg run screencast --host` and `--discover`.
import manifest from "../mod.json" with { type: "json" };

const c = manifest.config;
export const DEFAULTS = { port: Number(c.port.default), discoveryPort: Number(c.discovery_port.default) };

/** Why a port setting is refused, or null; the bridge would use the default for it. */
export const portError = (v: string): string | null =>
  /^[1-9]\d{0,4}$/.test(v) && Number(v) <= 65535 ? null : "a port is a number from 1 to 65535";

/** A usable port from a stored setting or manifest default, else null. */
export const portValue = (value: unknown): string | null => {
  if (typeof value !== "string") return null;
  const v = value.trim();
  return portError(v) ? null : v;
};

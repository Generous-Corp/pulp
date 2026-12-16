import { spawnSync } from "node:child_process";

/**
 * @template Detail
 * @typedef {{
 *   schema: "pulp.control.receipt.v1",
 *   receipt_id: string,
 *   operation_id: string,
 *   explanation: string
 * } & (
 *   { state: "completed", detail: Detail } |
 *   { state: "admitted" | "running" | "failed" | "cancelled" |
 *       "completed_after_revocation" | "unknown_needs_refresh", detail: unknown }
 * )} ControlReceipt
 */

/**
 * @typedef {{
 *   state_generation: number,
 *   catalog_generation: number,
 *   parameters: { id: number, value: number, normalized: number }[]
 * }} StateSnapshot
 */

/**
 * @typedef {{ receipt_id: string, applied: boolean, state_generation: number }} GestureResult
 */

/**
 * Connect to one registered live instance via the installed Pulp CLI.
 * Supply a broker-issued develop grant for writes. Acquire the controller before writing.
 *
 * @param {{ instanceId: string, executable?: string, grantId?: string }} options
 */
export function createControlStateClient({ instanceId, executable = "pulp", grantId }) {
    /**
     * @template Detail
     * @param {string} operation
     * @param {object} input
     * @returns {ControlReceipt<Detail>}
     */
    function call(operation, input) {
        const args = ["control", "call", "--instance", instanceId, operation,
            "--params", JSON.stringify(input), "--json"];
        if (grantId)
            args.push("--grant", grantId);

        const result = spawnSync(executable, args, {
            encoding: "utf8", timeout: 20_000, maxBuffer: 4 * 1024 * 1024,
        });
        if (result.error)
            throw result.error;

        const receipt = JSON.parse(result.stdout);
        if (receipt?.schema !== "pulp.control.receipt.v1" ||
            receipt.operation_id !== operation || typeof receipt.receipt_id !== "string") {
            throw new Error(receipt?.explanation || "Pulp did not return a control receipt");
        }
        return receipt;
    }

    return {
        acquireController: () => call("dev.pulp.session/control@1", { action: "acquire" }),
        releaseController: () => call("dev.pulp.session/control@1", { action: "release" }),

        /** @returns {ControlReceipt<StateSnapshot>} */
        readState() {
            return call("dev.pulp.state/read@1", { include_catalog: true });
        },

        /**
         * @param {{ parameterId: number, normalizedValue: number, idempotencyKey: string }} input
         * @returns {ControlReceipt<GestureResult>}
         */
        writeParameter({ parameterId, normalizedValue, idempotencyKey }) {
            return call("dev.pulp.state/parameter-gesture@1", {
                parameter_id: parameterId,
                normalized_value: normalizedValue,
                idempotency_key: idempotencyKey,
            });
        },
    };
}

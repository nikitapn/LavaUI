(* VAR_EXTERNAL binding: remote tags reach the program through the tag table,
 * which the comms stack fills in by OPC UA node path. The TAGS block below is
 * what `stvm-run --tag` publishes before the scan, standing in for that stack.
 *
 * The scenario: the pump status link is dead (BadNoCommunication) while the
 * flow reading is merely stale (UncertainLastUsableValue). A dead status must
 * not be trusted, but it also must not disable the whole interlock -- the
 * definite-FALSE short circuit keeps the permissive meaningful.
 *)

VAR_EXTERNAL
    PumpStatus : BOOL QUALIFIED := REMOTE('/WATER_PUMP/STATUS.OUT', '/WATER_PUMP/STATUS.Q');
    PumpFlow   : REAL QUALIFIED := REMOTE('/WATER_PUMP/FLOW.OUT',   '/WATER_PUMP/FLOW.Q');
    EStop      : BOOL QUALIFIED := REMOTE('/PANEL/ESTOP.OUT',       '/PANEL/ESTOP.Q');
END_VAR

VAR_GLOBAL
    RunCommand : BOOL;   (* drives a physical output pin *)
END_VAR

PROGRAM TagDemo
VAR
    permissive : BOOL;
    flow       : REAL;
END_VAR
    (* EStop is Good and FALSE, so `EStop OR <bad>` cannot be decided by it;
       but `EStop AND ...` would be. Here the estop being TRUE and Good decides
       the OR outright, so quality stays Good despite PumpStatus being dead. *)
    PRINT_BOOL(IS_GOOD(EStop OR PumpStatus));   (* TRUE: EStop decides *)
    PRINT_BOOL(IS_BAD(PumpStatus));             (* TRUE: link is dead  *)
    PRINT_BOOL(IS_UNCERTAIN(PumpFlow));         (* TRUE: stale reading *)

    (* A dead status is not trusted: fail safe to "not running". *)
    permissive := VALUE_OR(PumpStatus, FALSE);
    PRINT_BOOL(permissive);                     (* FALSE *)

    (* A stale flow reading is still usable -- hold it rather than zeroing. *)
    flow := HOLD_LAST(PumpFlow);
    PRINT_REAL(flow);                           (* 0: never had a Good sample *)
    PRINT_REAL(VALUE_OR(PumpFlow, -1.0));       (* -1: Uncertain is not Good  *)

    RunCommand := permissive;
    PRINT_BOOL(RunCommand);                     (* FALSE *)
END_PROGRAM

(* TAGS:
/WATER_PUMP/STATUS.OUT=1:0x80310000
/WATER_PUMP/FLOW.OUT=12.5:0x40900000
/PANEL/ESTOP.OUT=1:0x00000000
*)

(* EXPECT:
TRUE
TRUE
TRUE
FALSE
0
-1
FALSE
*)

(* Quality propagation semantics, exercised entirely in-language via
 * WITH_QUALITY so no comms stack is needed. See tests/cases/quality_tags.st for
 * the VAR_EXTERNAL / OPC UA binding path.
 *
 * The interesting rule is the AND/OR short circuit: an operand that is known
 * Good and already decides the result makes the whole expression Good, even
 * when the other operand is Bad. Without it, one dead link would degrade every
 * interlock mentioning it.
 *)

VAR_GLOBAL
    GOOD : INT := 16#00000000;
    UNC  : INT := 16#40900000;   (* UncertainLastUsableValue *)
    BAD  : INT := 16#80310000;   (* BadNoCommunication       *)
END_VAR

PROGRAM Quality
VAR
    gT, gF, bT, bF, uT : BOOL QUALIFIED;
    gi, bi             : INT QUALIFIED;
    i                  : INT;
    t                  : INT QUALIFIED;
END_VAR
    gT := WITH_QUALITY(TRUE,  GOOD);
    gF := WITH_QUALITY(FALSE, GOOD);
    bT := WITH_QUALITY(TRUE,  BAD);
    bF := WITH_QUALITY(FALSE, BAD);
    uT := WITH_QUALITY(TRUE,  UNC);

    (* --- severity inspection --- *)
    PRINT_BOOL(IS_GOOD(gT));            (* TRUE  *)
    PRINT_BOOL(IS_BAD(bT));             (* TRUE  *)
    PRINT_BOOL(IS_UNCERTAIN(uT));       (* TRUE  *)
    PRINT_BOOL(IS_GOOD(uT));            (* FALSE *)

    (* --- AND: a definite FALSE decides, so quality stays Good --- *)
    PRINT_BOOL(IS_GOOD(gF AND bT));     (* TRUE  : lhs decides *)
    PRINT_BOOL(IS_GOOD(bT AND gF));     (* TRUE  : rhs decides *)
    PRINT_BOOL(IS_GOOD(gT AND bT));     (* FALSE : nothing decides *)
    PRINT_BOOL(VALUE_OR(gF AND bT, TRUE));   (* FALSE *)

    (* --- OR: a definite TRUE decides --- *)
    PRINT_BOOL(IS_GOOD(gT OR bF));      (* TRUE  : lhs decides *)
    PRINT_BOOL(IS_GOOD(bF OR gT));      (* TRUE  : rhs decides *)
    PRINT_BOOL(IS_GOOD(gF OR bT));      (* FALSE : nothing decides *)
    PRINT_BOOL(VALUE_OR(gT OR bF, FALSE));   (* TRUE *)

    (* --- arithmetic has no shortcut: worst severity wins --- *)
    gi := WITH_QUALITY(10, GOOD);
    bi := WITH_QUALITY(4,  BAD);
    PRINT_BOOL(IS_GOOD(gi + gi));       (* TRUE  *)
    PRINT_BOOL(IS_BAD(gi + bi));        (* TRUE  *)
    PRINT_INT(VALUE_OR(gi + bi, -1));   (* -1: substitute, since Bad *)
    PRINT_INT(VALUE_OR(gi + gi, -1));   (* 20 *)

    (* Uncertain sits between Good and Bad, and Bad wins the join. *)
    PRINT_BOOL(IS_UNCERTAIN(uT AND gT));    (* TRUE  *)
    PRINT_BOOL(IS_BAD(uT AND bT));          (* TRUE  *)

    (* --- HOLD_LAST freezes the most recent Good value --- *)
    FOR i := 1 TO 4 DO
        IF i MOD 2 = 1 THEN
            t := WITH_QUALITY(i, GOOD);
        ELSE
            t := WITH_QUALITY(i, BAD);
        END_IF;
        PRINT_INT(HOLD_LAST(t));        (* 1 1 3 3 *)
    END_FOR;

    (* --- comparisons propagate, and discharge collapses to a decision --- *)
    PRINT_BOOL(IS_BAD(gi > bi));        (* TRUE  *)
    PRINT_BOOL(VALUE_OR(gi > bi, FALSE));   (* FALSE: substituted *)
    PRINT_INT(QUALITY_OF(gi + bi) - QUALITY_OF(bi));  (* 0: code preserved *)
END_PROGRAM

(* EXPECT:
TRUE
TRUE
TRUE
FALSE
TRUE
TRUE
FALSE
FALSE
TRUE
TRUE
FALSE
TRUE
TRUE
TRUE
-1
20
TRUE
TRUE
1
1
3
3
TRUE
FALSE
0
*)

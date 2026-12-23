(* BOOL logic and REAL comparison -- distinct opcode paths from the INT ones. *)

FUNCTION Between : BOOL
VAR_INPUT
    v   : REAL;
    lo  : REAL;
    hi  : REAL;
END_VAR
    Between := (v >= lo) AND (v <= hi);
END_FUNCTION

PROGRAM Types
VAR
    p, q : BOOL;
    x    : REAL := 1.5;
    n    : INT;
END_VAR
    p := TRUE;
    q := FALSE;

    PRINT_BOOL(p AND q);
    PRINT_BOOL(p OR q);
    PRINT_BOOL(p XOR q);
    PRINT_BOOL(NOT p);
    PRINT_BOOL(p = q);
    PRINT_BOOL(p <> q);

    (* REAL comparisons *)
    PRINT_BOOL(x > 1.0);
    PRINT_BOOL(x = 1.5);
    PRINT_BOOL(Between(x, 1.0, 2.0));
    PRINT_BOOL(Between(x, 2.0, 3.0));

    (* mixed INT/REAL promotes to REAL *)
    n := 2;
    PRINT_BOOL(n > x);
    PRINT_REAL(n + 0.25);

    (* bitwise AND/OR/XOR on INT share the BOOL opcodes *)
    PRINT_INT(12 AND 10);
    PRINT_INT(12 OR 10);
    PRINT_INT(12 XOR 10);
END_PROGRAM

(* EXPECT:
FALSE
TRUE
TRUE
FALSE
FALSE
TRUE
TRUE
TRUE
TRUE
FALSE
TRUE
2.25
8
14
6
*)

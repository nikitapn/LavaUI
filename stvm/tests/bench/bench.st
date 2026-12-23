(* Benchmark workload for the register VM.
 *
 * Deliberately compute-bound and print-free: the goal is to measure dispatch
 * and operand traffic, not the host's printf. It mixes:
 *
 *   - tight integer loops with loop-invariant constants
 *   - deep expression trees
 *   - recursion and call-heavy code
 *   - float arithmetic
 *)

VAR_GLOBAL
    sink : INT := 0;
END_VAR

(* Deep expression tree. *)
FUNCTION Poly : INT
VAR_INPUT
    x : INT;
END_VAR
    Poly := ((x * x + 3 * x) - (x + 7)) * ((x - 2) * (x + 5) + (x * 3 - 1));
END_FUNCTION

FUNCTION Collatz : INT
VAR_INPUT
    n : INT;
END_VAR
VAR
    steps : INT := 0;
END_VAR
    WHILE n <> 1 DO
        IF n MOD 2 = 0 THEN
            n := n / 2;
        ELSE
            n := 3 * n + 1;
        END_IF;
        steps := steps + 1;
    END_WHILE;
    Collatz := steps;
END_FUNCTION

FUNCTION Fib : INT
VAR_INPUT
    n : INT;
END_VAR
    IF n < 2 THEN
        Fib := n;
        RETURN;
    END_IF;
    Fib := Fib(n - 1) + Fib(n - 2);
END_FUNCTION

FUNCTION FloatMix : REAL
VAR_INPUT
    iters : INT;
END_VAR
VAR
    i   : INT;
    acc : REAL := 0.0;
    t   : REAL;
END_VAR
    FOR i := 1 TO iters DO
        t := i;
        acc := acc + (t * 1.5 - 0.25) / 3.0;
    END_FOR;
    FloatMix := acc;
END_FUNCTION

PROGRAM Bench
VAR
    i     : INT;
    total : INT := 0;
    f     : REAL;
END_VAR
    (* tight loop with loop-invariant constants *)
    FOR i := 1 TO 20000 DO
        total := total + Poly(i MOD 97);
    END_FOR;

    FOR i := 1 TO 3000 DO
        total := total + Collatz(i MOD 500 + 1);
    END_FOR;

    total := total + Fib(21);

    f := FloatMix(20000);
    IF f > 0.0 THEN
        total := total + 1;
    END_IF;

    sink := total;
    PRINT_INT(sink);
END_PROGRAM

(* EXPECT:
2082087152
*)

(* FUNCTIONs, recursion, VAR_GLOBAL retained state, and forward references. *)

VAR_GLOBAL
    counter : INT := 100;
    scale   : REAL := 2.5;
END_VAR

FUNCTION Square : INT
VAR_INPUT
    x : INT;
END_VAR
    Square := x * x;            (* assigning to the function's own name sets the result *)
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

FUNCTION Bump : INT
VAR_INPUT
    delta : INT;
END_VAR
    counter := counter + delta;    (* globals persist across calls *)
    Bump := counter;
END_FUNCTION

(* Declared after its first use, to exercise forward references. *)
FUNCTION Scaled : REAL
VAR_INPUT
    v : INT;
END_VAR
    Scaled := v * scale;
END_FUNCTION

PROGRAM Main
VAR
    i : INT;
END_VAR
    PRINT_INT(Square(7));
    PRINT_INT(Fib(10));

    FOR i := 1 TO 3 DO
        PRINT_INT(Bump(10));
    END_FOR;

    PRINT_REAL(Scaled(4));
END_PROGRAM

(* EXPECT:
49
55
110
120
130
10
*)

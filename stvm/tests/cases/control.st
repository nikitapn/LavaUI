(* IF / ELSIF / ELSE, WHILE, REPEAT, FOR (including a negative BY) and EXIT. *)

PROGRAM Control
VAR
    i   : INT;
    sum : INT := 0;
    n   : INT := 5;
END_VAR
    IF n > 10 THEN
        PRINT_INT(1);
    ELSIF n > 3 THEN
        PRINT_INT(2);
    ELSE
        PRINT_INT(3);
    END_IF;

    (* WHILE *)
    i := 0;
    sum := 0;
    WHILE i < 5 DO
        sum := sum + i;
        i := i + 1;
    END_WHILE;
    PRINT_INT(sum);

    (* REPEAT runs its body at least once, even though the guard is already true *)
    i := 100;
    REPEAT
        i := i + 1;
    UNTIL i > 0
    END_REPEAT;
    PRINT_INT(i);

    (* FOR, counting up *)
    sum := 0;
    FOR i := 1 TO 5 DO
        sum := sum + i;
    END_FOR;
    PRINT_INT(sum);

    (* FOR, counting down *)
    sum := 0;
    FOR i := 10 TO 1 BY -3 DO
        sum := sum + i;
    END_FOR;
    PRINT_INT(sum);

    (* EXIT leaves the innermost loop *)
    sum := 0;
    FOR i := 1 TO 100 DO
        IF i > 4 THEN
            EXIT;
        END_IF;
        sum := sum + i;
    END_FOR;
    PRINT_INT(sum);

    (* short-circuit AND: the right operand must not be evaluated when i = 0 *)
    i := 0;
    IF (i <> 0) AND (100 / i > 1) THEN
        PRINT_BOOL(TRUE);
    ELSE
        PRINT_BOOL(FALSE);
    END_IF;
END_PROGRAM

(* EXPECT:
2
10
101
15
22
10
FALSE
*)

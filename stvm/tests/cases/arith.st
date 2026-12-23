(* Integer and real arithmetic, precedence, and implicit INT -> REAL promotion. *)

PROGRAM Arith
VAR
    a : INT := 7;
    b : INT := 3;
    r : REAL;
END_VAR
    PRINT_INT(a + b * 2);       // precedence: 7 + 6
    PRINT_INT((a + b) * 2);
    PRINT_INT(a - b);
    PRINT_INT(a / b);           // truncating integer division
    PRINT_INT(a MOD b);
    PRINT_INT(-a);
    PRINT_INT(16#FF);
    PRINT_INT(2#1011);

    r := a;                     (* implicit INT -> REAL *)
    r := r / 2.0;
    PRINT_REAL(r);

    PRINT_REAL(1.5 + 2.25);
    PRINT_INT(ABS(-42));
    PRINT_INT(MIN(3, 9));
    PRINT_INT(MAX(3, 9));
END_PROGRAM

(* EXPECT:
13
20
4
2
1
-7
255
11
3.5
3.75
42
3
9
*)

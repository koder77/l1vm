; Compiler test: raw L1VM escape hatch and homoiconic code generation.
; Each check prints "ok   " or "FAIL"; the final value is PASS.

(define check (lambda (label ok)
  (if ok
      (begin (write "ok   ") (write label) (newline))
      (begin (write "FAIL ") (write label) (newline)))))

; A macro that builds the body of a raw L1VM form as Lisp data.
(defmacro raw-times (dst a b)
  `(l1vm (,a ,b * ,dst :=)))

(defparameter rawval 21)
(defparameter rawres 0)

(defun raw-double ()
  (l1vm (set int64 1 rawtwo 2))
  (raw-times rawres rawval rawtwo))

; Literal raw code in main.
(l1vm
  (set int64 1 rawlocal 5)
  (rawlocal rawlocal * rawlocal :=)
  (rawlocal :print_lni !))

(l1vm
  (set string 32 rawmsg "raw l1vm ok")
  (rawmsg :print_lns !))

; Quoted raw code is unwrapped to the same instructions.
(l1vm '(zero rawres :=))
(check "quoted raw" (= rawres 0))

(l1vm (set int64 1 rawseven 7))
(brackets (rawval rawseven + rawres :=))
(check "brackets alias" (= rawres 28))

(setq rawval 21)
(raw-double)
(check "macro generated raw" (= rawres 42))

; Verbatim strings carry anything the reader cannot express.
(l1vm "    // verbatim raw line")

(write "raw-l1vm done")
(newline)
"PASS"

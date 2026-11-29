(import (chezscheme))
(parameterize ([optimize-level 3])
  (compile-program (cadr (command-line)) (caddr (command-line))))

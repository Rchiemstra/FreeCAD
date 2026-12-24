# SPDX-License-Identifier: LGPL-2.1-or-later

# pre-commit removes spaces at line ends and empty lines at the end of files in
# src/Base. Do the same here, so that the output is exactly the committed file.
(cd "$(dirname "$0")" && \
  flex -oQuantity.lex.c Quantity.l && \
  bison -oQuantity.tab.c Quantity.y && \
  sed -i '1s|^|// SPDX-License-Identifier: LGPL-2.1-or-later AND GPL-3.0-or-later WITH Bison-exception-2.2\n\n// clang-format off\n|' Quantity.tab.c && \
  sed -i '1s|^|// SPDX-License-Identifier: LGPL-2.1-or-later\n\n// clang-format off\n|' Quantity.lex.c && \
  sed -i 's/[[:space:]]*$//' Quantity.tab.c Quantity.lex.c && \
  sed -i -e ':a' -e '/^\n*$/{$d;N;ba' -e '}' Quantity.tab.c Quantity.lex.c \
)

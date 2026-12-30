#ifndef LIBMDF_UNICODE_CLASSIFY_H
#define LIBMDF_UNICODE_CLASSIFY_H

int mdf_unicode_is_whitespace(unsigned long codepoint);
/* UTF-8 bytes of a potential non-ASCII space, zero on rejection,
 * or -1 on a complete match. */
int mdf_unicode_space_step(int prefix, unsigned char byte);
/* 'P' for punctuation, 'S' for symbols, zero for all other characters. */
int mdf_unicode_delimiter_class(unsigned long codepoint);
int mdf_unicode_is_opening_punctuation(unsigned long codepoint);
int mdf_unicode_is_closing_punctuation(unsigned long codepoint);

#endif

/**
 * @file stevensStringLib.h
 * @author Jeff Stevens (jeff@bucephalusstudios.com)
 * @brief An easy-to-use C++ library with convenient functions for working with strings.
 * @version 1.0
 * @date 1-12-24
 * @copyright Copyright (c) Bucephalus Studios 2023
 * 
 * Created and released under the MIT license. See the LICENSE file in the repository folder.
 * 
 * If you'd like to buy me a coffee or send me a tip for my work on this library, you can do that here: https://ko-fi.com/bucephalus_studios
 * 
 * Thank you very, very much for being interested in my code! I hope it serves you well <3
 *
 * @par Encoding convention
 * Every function in this library takes and returns UTF-8 encoded std::string - that is the one
 * canonical form all string-processing logic here (character counting, display width, wrapping,
 * resizing, etc.) operates on. This isn't a limitation of what this library can work with, it's a
 * deliberate design choice: a function that measures/cuts/counts characters has to decode bytes
 * into characters somehow, and that decoding step is different per encoding, so every function
 * has to either (a) assume one fixed, already-decoded form, or (b) carry per-encoding branching
 * internally. Since (a) and (b) do the exact same decode work either way, (a) is strictly
 * better: callers who already have UTF-8 (the common case, and what std::string conventionally
 * holds throughout most C++ code) pay zero conversion cost, and callers chaining several
 * operations on the same non-UTF-8 source (e.g. charCount() then wrapToWidth() then
 * resizeToCodepoints()) decode once instead of once per call.
 *
 * For text that starts or ends in a different Unicode transformation format, convert at that
 * boundary with utf8to16()/utf16to8() (UTF-16) or utf8to32()/utf32to8() (UTF-32) - use the
 * result with every other function in this library normally. Legacy 8-bit charsets (Shift-JIS,
 * Windows-1252, etc.) aren't supported by this library - they use an entirely different
 * character-numbering scheme from Unicode and would need real per-encoding mapping tables to
 * convert, which is a job for a dedicated conversion library, not something this library invents.
 */


#pragma once

#include<iostream>
#include<algorithm>
#include<vector>
#include<string>
#include<string_view>
#include<limits>
#include<sstream>
#include<fstream>
#include<cctype>
#include<locale>
#include<charconv>
#include<cmath>
#include<map>
#include<unordered_map>
#include<random>

#include<utf8.h> // utf8cpp - UTF-8 <-> UTF-32 codec, see utf8to32()/circularIndex()
#include<utf8proc.h> // per-codepoint display width (East Asian Width), see lineDisplayWidth()


namespace stevensStringLib
{
    /**
     * Implementation details not meant to be called directly by users of this header-only
     * library (stevensStringLib has no compiled .cpp/private section to hide these behind, so
     * this namespace is the idiomatic header-only-library substitute - same convention used by
     * e.g. {fmt} and nlohmann::json).
    */
    namespace detail
    {
        /**
         * The display width (0/1/2 terminal columns) of a single already-decoded Unicode
         * codepoint, via utf8proc_charwidth() (the Unicode East Asian Width property). Shared
         * building block behind lineDisplayWidth(), findWrapCut(), and truncateToDisplayWidth()
         * so all three agree on one width answer per codepoint.
         *
         * The cast to utf8proc_int32_t is not an encoding conversion - char32_t (C++'s built-in
         * codepoint type) and utf8proc_int32_t (utf8proc's own C-library integer typedef for the
         * same concept) are two independently-named types for the identical 32-bit value; the
         * cast only satisfies the C API's parameter type, no bits change.
         *
         * @param codepoint - A single, already-decoded Unicode codepoint.
         *
         * @retval size_t - The number of terminal columns this codepoint occupies (0, 1, or 2).
        */
        inline size_t codepointDisplayWidth(char32_t codepoint)
        {
            int charWidth = utf8proc_charwidth(static_cast<utf8proc_int32_t>(codepoint));
            return static_cast<size_t>(std::max(0, charWidth));
        }


        /**
         * Byte offsets into a line, returned by findWrapCut().
        */
        struct WrapCut
        {
            size_t segmentEnd; // byte offset where this wrapped segment ends (exclusive)
            size_t nextStart;  // byte offset where the next segment should start (skips a break space, if used)
        };


        /**
         * Given a single line of UTF-8 text (no embedded line breaks) and a maximum display width
         * (in terminal columns), find where to cut it so the first piece fits within maxWidth
         * columns - preferring to break at the last space that fits (so words aren't split across
         * lines), and falling back to a force-break if no space is found. Implementation detail
         * behind the public wrapToWidth() - see that function's doc comment for the public API.
         *
         * Operates as a single forward streaming pass over line's UTF-8 bytes (via utf8::next()),
         * remembering the byte offset of the last space seen as it walks. This answers both "does
         * it fit" and "where's the best break point" in one pass with no std::u32string decode -
         * by the time the width budget would be exceeded, the best break point (if any) is
         * already known from having been tracked during the same walk, so no separate backward
         * search is needed.
         *
         * Always makes forward progress: if even the very first codepoint alone exceeds maxWidth,
         * it is still consumed rather than returning a zero-length cut (a single glyph can't be
         * wrapped internally - the same tradeoff real terminals and word processors make when a
         * column is narrower than one character).
         *
         * @param line - A single line of UTF-8 text (no embedded line breaks).
         * @param maxWidth - The maximum number of terminal columns available for this line.
         *
         * @retval WrapCut - segmentEnd/nextStart are both line.length() if the whole line fits.
        */
        inline WrapCut findWrapCut(const std::string_view & line, size_t maxWidth)
        {
            if(line.empty())
            {
                return { 0, 0 };
            }

            size_t width = 0;
            size_t lastSpaceStart = std::string_view::npos; // byte offset where the last-seen space starts
            size_t lastSpaceEnd = std::string_view::npos;   // byte offset right after that space

            auto it = line.begin();
            const auto end = line.end();

            while(it != end)
            {
                auto codepointStart = it;
                size_t startOffset = static_cast<size_t>(codepointStart - line.begin());
                utf8::utfchar32_t codepoint = utf8::next(it, end); // advances it past this codepoint
                size_t afterOffset = static_cast<size_t>(it - line.begin());

                size_t codepointWidth = codepointDisplayWidth(codepoint);
                if(width + codepointWidth > maxWidth)
                {
                    // If the codepoint that just overflowed is itself a space (and isn't the
                    // very first codepoint - see the forward-progress guarantee below), everything
                    // before it fit exactly, and the space itself is dropped from the output when
                    // used as a break point (see nextStart above) - so it doesn't need to "fit" to
                    // be a valid, in fact ideal, break point right at the boundary.
                    if(codepoint == U' ' && startOffset > 0)
                    {
                        return { startOffset, afterOffset };
                    }
                    if(lastSpaceStart != std::string_view::npos)
                    {
                        return { lastSpaceStart, lastSpaceEnd };
                    }
                    // No usable space - force-break, but guarantee at least one codepoint of
                    // forward progress (see doc comment above).
                    size_t cut = (startOffset == 0) ? afterOffset : startOffset;
                    return { cut, cut };
                }

                width += codepointWidth;
                if(codepoint == U' ')
                {
                    lastSpaceStart = startOffset;
                    lastSpaceEnd = afterOffset;
                }
            }

            return { line.length(), line.length() };
        }


        /**
         * Given a single line of UTF-8 text (no embedded line breaks) and a maximum display width
         * (in terminal columns), return the byte offset marking the end of the longest leading
         * prefix that fits within maxWidth columns. Unlike findWrapCut(), this has no concept of
         * "words" to avoid splitting - a straight truncation. Implementation detail behind the
         * public resizeToDisplayWidth() - see that function's doc comment for the public API.
         *
         * Same forward-progress guarantee as findWrapCut(): a non-empty line always yields at
         * least one codepoint's worth of bytes, even if that codepoint alone exceeds maxWidth.
         *
         * @param line - A single line of UTF-8 text (no embedded line breaks).
         * @param maxWidth - The maximum number of terminal columns available.
         *
         * @retval size_t - Byte offset in line marking the end of the prefix that fits
         *                  (line.length() if the whole thing fits).
        */
        inline size_t truncateToDisplayWidth(const std::string_view & line, size_t maxWidth)
        {
            if(line.empty())
            {
                return 0;
            }

            size_t width = 0;
            auto it = line.begin();
            const auto end = line.end();

            while(it != end)
            {
                auto codepointStart = it;
                size_t startOffset = static_cast<size_t>(codepointStart - line.begin());
                utf8::utfchar32_t codepoint = utf8::next(it, end);
                size_t afterOffset = static_cast<size_t>(it - line.begin());

                size_t codepointWidth = codepointDisplayWidth(codepoint);
                if(width + codepointWidth > maxWidth)
                {
                    return (startOffset == 0) ? afterOffset : startOffset;
                }
                width += codepointWidth;
            }

            return line.length();
        }
    }


    /**
     * @deprecated
     * In C++23 and onward, please use the std::string::contains() method instead of this function.
     * 
     * Given a string, determine whether it has an occurrence of the substring somewhere 
     * within it.
     * 
     *  @param str - The std::string we are examining to see if it contains the substring.
     *  @param substring - The substring we are checking to if it is contained in str.
     * 
     *  @retval bool - indicates that input std::string contains the substring (true) or not (false).
     */
    inline bool contains(   const std::string_view & str,
                            const std::string_view & substring   )
    {
        return (str.find(substring) != std::string::npos);
    }


    /**
     * @deprecated
     * In C++23 and onward, please use the std::string::contains() method instead of this function.
     * 
     * Given a string, determine whether it has an occurrence of a character somewhere 
     * within it.
     * 
     *  @param str - The std::string we are examining to see if it contains the substring.
     *  @param ch - The char we are checking to see if it is contained in str.
     * 
     *  @retval bool -  indicates that input std::string contains the substring (true) or not (false).
     */
    inline bool contains(   const std::string_view & str,
                            const char ch  )
    {
        return (str.find(ch) != std::string::npos);
    }


    /**
     * @brief Given a string, determine if it contains only the characters in the given string.
     * 
     * Example:
     * containsOnly("11101112222","12")
     * 
     * Result: false, str contains the character '0', which is not equal to '1', or '2';
     * 
     * @param str - The std::string we are checking to see if it only contains characters present in the chars string.
     * @param chars - A std::string of characters we are checking to see if str contains any characters that are not in chars.
     * @retval bool - true if str contains only instances of keys in substrs. False if str contains at least one substring that is not present as a key in substrs.
     */
    inline bool containsOnly(   const std::string_view & str,
                                const std::string_view & chars )
    {
        //If chars is empty, we are limiting a std::string that returns as true to also be empty.
        if(chars.empty())
        {
            if(str.empty())
            {
                //The std::string contains nothing and it can only contain no characters, therefore return true
                return true;
            }
            else
            {
                //The std::string contains something while it can only contain no characters, therefore return false
                return false;
            }
        }

        return str.find_first_not_of(chars) == std::string::npos;
    }


     /**
     * Given a std::string str, erase the last n characters of the string.
     * 
     * Credit to Varun: https://thispointer.com/remove-last-n-characters-from-a-string-in-c/
     * 
     * @param str - The std::string we want to erase characters from the end of.
     * @param n - The number of characters we want to erase
     * 
     * @retval std::string - The string str having n characters erased from the end of it.
    */
    inline std::string eraseCharsFromEnd(   std::string str,
                                            size_t n   )
    {
        //Can't erase from empty strings, and we can't erase more characters from the std::string than what we have
        if(str.size() <= n)
        {
            return "";
        }

        str.erase(str.size() - n);
        return str;
    }


    /**
     * @brief Given a std::string str, erase the first n characters of the string.
     * 
     * Credit to Michael Krelin: https://stackoverflow.com/a/12692267/16511184
     * 
     * @param str - The std::string we want to erase characters from the start of.
     * @param n - The number of characters we want to erase
     * 
     */
    inline std::string eraseCharsFromStart( std::string str,
                                            size_t n    )
    {
        //Can't erase from empty strings, and we can't erase more characters from the std::string than what we have
        if(str.size() <= n)
        {
            return "";
        }

        str.erase(0, n);
        return str;
    }


    /**
     * @deprecated
     * In C++20 and onward, please use std::string.starts_with instead.
     * 
     * @brief Check a std::string to see if it begins with a substring.
     * 
     * @param str - The std::string we are checking to see if it begins with another substring.
     * @param substr - The substring we are checking the beginning of str against to see if they are equal.
     * 
     * @retval bool - True if the std::string str begins with substr. False if the std::string str does NOT begin with substr.
     */
    inline bool startsWith(     const std::string_view & str, 
                                const std::string_view & substr )
    {
        //If the substring is longer than the string, then it's not possible for the std::string to start with the substring
        if(str.length() < substr.length())
        {
            return false;
        }
        //Check the beginning of str to see if it is equivalent to substr
        if(str.substr(0,substr.length()) == substr)
        {
            return true;
        }
        return false;
    }


    /**
     * @brief Check a std::string to see if it ends with a substring.
     * 
     * @param str - The std::string we are checking the end of to see if it ends with substr.
     * @param substr - The substr we are checking to see if str ends with.
     * 
     * @retval bool - True if the std::string str ends with substr. False if the str does not end with with substr.
     */
    inline bool endsWith(   const std::string_view & str,
                            const std::string_view & substr    )
    {
        //If the substring is longer than the string, then it's not possible for the std::string to start with the substring
        if (str.size() < substr.size())
        {
            return false;
        }
        return std::equal(substr.rbegin(), substr.rend(), str.rbegin());
    }


    /**
     * Given a std::string str, find all occurrences of a substring within it. Returns a vector of all of the indices that the substring
     * occurs at within the std::string str.
     * 
     * Credit to Benjamin Lindley: https://stackoverflow.com/a/4034809
     * 
     * @param str - The std::string we are searching for the substring in.
     * @param substr - The substring we are looking for within std::string str.
     * 
     * @retval std::vector<size_t> - A vector containing all indices in increasing order that the substr occurs at.
    */
    inline std::vector<size_t> findAll(     const std::string & str,
                                            const std::string & substr  )
    {
        std::vector<size_t> positions;

        size_t pos = str.find(substr, 0);
        while(pos != std::string::npos)
        {
            positions.push_back(pos);
            pos = str.find(substr,pos+1);
        }

        return positions;
    }


    /**
     * Given a std::string str, find all occurrences of a character within it. Returns a vector of all of the indices that the character
     * occurs at within the std::string str.
     * 
     * Credit to Benjamin Lindley: https://stackoverflow.com/a/4034809
     * 
     * @param str - The std::string we are searching for the substring in.
     * @param ch - The character we are looking for within std::string str.
     * 
     * @retval std::vector<size_t> - A vector containing all indices in increasing order that ch occurs at.
    */
    inline std::vector<size_t> findAll(     const std::string & str,
                                            const char ch  )
    {
        std::vector<size_t> positions;

        size_t pos = str.find(ch, 0);
        while(pos != std::string::npos)
        {
            positions.push_back(pos);
            pos = str.find(ch,pos+1);
        }

        return positions;
    }


    /**
     * Separates a std::string by a separator character. Returns a vector of strings that were separated.
     * 
     * Example:
     * 
     * std::vector<std::string> result = separate("John,Gina,Sebastian,Nick");
     * 
     * //Value of result is: {"John","Gina","Sebastian","Nick"}
     * 
     * @param str - The std::string we intend to separate with this function.
     * @param separator - The char we intend to separate str by.
     * @param omitEmptyStrings - If true, do not include empty strings in the returned vector.
     *
     * @retval std::vector<std::string> - A vector of substrings of the original string that have been split up by all occurrences of the separator parameter
     */
    inline std::vector<std::string> separate(   const std::string_view & str,
                                                const char separator = ',',
                                                const bool omitEmptyStrings = true  )
    {
        //If we are given an empty string, just return an empty vector
        if(str.empty())
        {
            return {};
        }

        //Initialize all the variables we'll be using in our loop
        std::vector<std::string> separatedStringsVec;
        std::string separatedString;
        size_t currSeparatorIndex;
        size_t prevSeparatorIndex = 0;

        //Loop until we've found all of the separator chars in the string_view
        while(true)
        {
            //Look for a separator char in the string_view
            currSeparatorIndex = str.find(separator, prevSeparatorIndex);
            //If the separator is not found, just get everything up until the end 
            if(currSeparatorIndex == std::string_view::npos)
            {
                separatedString = str.substr(prevSeparatorIndex, str.length());
                separatedStringsVec.push_back(separatedString);
                break;
            }
            //Once we've found the index, of the separator char, get all of the std::string that we jumped over since the last separator character
            separatedString = str.substr(prevSeparatorIndex, currSeparatorIndex-prevSeparatorIndex);
            //Push it bank into our vector
            separatedStringsVec.push_back(separatedString);
            //Set the prevSeparatorIndex to currSeparatorIndex now
            prevSeparatorIndex = currSeparatorIndex + 1;
        }

        //If we are omitting empty strings in our result, erase all of that we found
        if(omitEmptyStrings)
        {
            separatedStringsVec.erase(std::remove(separatedStringsVec.begin(), separatedStringsVec.end(), ""), separatedStringsVec.end());
        }

        return separatedStringsVec;
    }


    /**
     * 
     * 
     * Variant of separate that lets you separate by strings instead of chars.
     * 
     * Separates a std::string by a separator substring. Returns a vector of strings that 
     * were separated by the separator substring.
     * 
     * Example:
     * 
     * std::vector<std::string> result = separate("Wakko and Yakko and Dot", " and ");
     * 
     * //Value of result is: {"Wakko","Yakko","Dot"}
     *
     * @param str - The std::string we intend to separate with this function.
     * @param separator - The substring of str we intend to separate it by.
     * @param omitEmptyStrings - If true, do not include empty strings in the returned vector.
     *
     * @retval std::vector<std::string> - A vector of substrings of the original string that have been split up by all occurrences of the separator parameter
     */
    inline std::vector<std::string> separate(   const std::string_view & str,
                                                const std::string_view & separator,
                                                const bool omitEmptyStrings = true  )
    {
        //If we have a single character separator, we can use a more efficient method
        if(separator.length() == 1)
        {
            return stevensStringLib::separate( str, separator[0], omitEmptyStrings );
        }

        //If separator is empty, split into individual characters (codepoints, not bytes - a raw
        //byte-by-byte split would shred a multi-byte character, e.g. Cyrillic/CJK, into invalid
        //fragments). Walks the original UTF-8 bytes once via utf8::next() and slices each
        //codepoint's byte range directly out of str - no need to decode into a std::u32string
        //and re-encode each codepoint back to UTF-8, since we never need the decoded codepoint
        //value itself, only where each character starts and ends.
        if(separator.empty())
        {
            std::vector<std::string> separatedStrings;
            separatedStrings.reserve(str.length()); // upper bound - codepoints <= bytes

            auto it = str.begin();
            const auto end = str.end();
            while(it != end)
            {
                auto charStart = it;
                utf8::next(it, end); // advances it past one codepoint
                separatedStrings.emplace_back(charStart, it);
            }
            return separatedStrings;
        }

        std::vector<std::string> separatedStrings;
        separatedStrings.reserve(8); // Reasonable default to avoid vector reallocations
        
        size_t start = 0;
        size_t pos = 0;
        
        // Direct search without building intermediate strings
        while((pos = str.find(separator, start)) != std::string_view::npos)
        {
            if(pos > start || !omitEmptyStrings)
            {
                // Construct std::string directly in vector memory - no temporary objects
                separatedStrings.emplace_back(str.data() + start, pos - start);
            }
            start = pos + separator.length();
        }
        
        // Handle final segment
        if(start < str.length() || (!omitEmptyStrings && start == str.length()))
        {
            separatedStrings.emplace_back(str.data() + start, str.length() - start);
        }

        return separatedStrings;
    }


    /**
     * @brief Given a vector of strings, concatenate them all into a single string, separating each std::string element 
     * in the final returned std::string by a given separator string. 
     * 
     * Essentially, reverses the operation of the separate function.
     * 
     * @param vec The vector of stringlike objects we wish to concatenate together
     * @param separator A std::string of characters that will be placed between all concatenated elements
     * 
     * @returns A std::string of all of the std::string elements in the vector concatenated with the separator std::string between each element.
     */
    inline std::string join(    const std::vector<std::string> & vec,
                                const std::string & separator,
                                const bool omitEmptyStrings = true  )
    {
        //If an empty vector is passed in for vec, return the empty string.
        if(vec.size() == 0)
        {
            return "";
        }

        //The std::string we will return
        std::string str = "";
        bool first = true;

        //Concatenate the vector together element-by-element
        for(int i = 0; i < vec.size(); i++)
        {
            //Check to see if the element at the current index is empty and if we're omitting empty strings. If so, we'll skip to the next index.
            if(vec[i].empty() && omitEmptyStrings)
            {
                continue;
            }
            //Add separator before non-first elements
            if(!first)
            {
                str += separator;
            }
            //For each element in the vector, concatenate it onto the end of the std::string
            str += vec[i];
            first = false;
        }

        //Return the joined vector of strings
        return str;
    }


    /**
     *  Returns a std::string with the first letter capitalized. If the std::string is empty, then we just return the empty string.
     * 
     *  @param str - The std::string we want to capitalize the first letter of.
     * 
     *  @retval std::string - The string str with the first letter capitalized.
     */
    inline std::string cap1stChar(std::string str)
    {
        if(str.length() > 0)
        {
            str[0] = std::toupper(str[0]);
        }
        return str;
    }


    /**
     * Returns a std::string with all characters in uppercase if possible.
     * 
     * Credit to this article: https://www.geeksforgeeks.org/conversion-whole-string-uppercase-lowercase-using-stl-c/
     * 
     * @param  str - The std::string we would like to make all uppercase.
     * 
     * @retval std::string - The parameter str, but all in uppercase!
     *  
    `*/
    inline std::string toUpper(std::string str)
    {
        std::transform(str.begin(), str.end(), str.begin(), [](unsigned char x) { return std::toupper(x); });
        return str;
    }


    /**
     * Returns a std::string with all characters in lowercase if possible.
     */
    inline std::string toLower(std::string str)
    {
        std::transform(str.begin(), str.end(), str.begin(), [](unsigned char x) { return std::tolower(x); });
        return str;
    }


    /**
     * Detects if a std::string is in the form of a valid C++ integer/integral type (bool, char, short, int, long int, long long int).
     * 
     * @param str - A std::string we are checking to see if it represents an integer/integral type.
     * 
     * @retval bool - true if the std::string str represents an integer, false otherwise.
    */
    inline bool isInteger( const std::string_view & str )
    {
        //Test to see if the std::string can be parsed into a long long int
        long long int value;
        const auto res = std::from_chars(   str.data(), 
                                            str.data() + str.size(), 
                                            value );

        //Return false if we have relevant errors
        if (res.ec == std::errc::invalid_argument)
        {
            return false;
        }
        else if (res.ec == std::errc::result_out_of_range)
        {
            return false;
        }

        //If we have a decimal point in the string, check to see if there are any nonzero digits to the right of the point
        char point = std::use_facet< std::numpunct<char> >(std::cout.getloc()).decimal_point();
        if(contains(str, point))
        {
            std::vector<std::string> wholeAndDecimalParts = stevensStringLib::separate(str, point, false);
            //Take the decimal part, and check to see if it contains anything other than zeroes
            if(!containsOnly(wholeAndDecimalParts[1], "0"))
            {
                return false;
            }
        }

        //Otherwise, return true
        return true;
    }


    /**
     * Detects if a std::string is in the form of a valid c++ floating point type (float, double, long double).
     * 
     * @param str - A std::string we are checking to see if it represents a floating point type.
     * 
     * @retval bool - true if the std::string str represents a floating point type. False otherwise.
    */
    inline bool isFloat( const std::string & str )
    {
        //Test to see if the std::string can be parsed into a long double
        long double value;
        const auto format = std::chars_format::general;
        const auto res = std::from_chars(   str.data(), 
                                            str.data() + str.size(), 
                                            value, 
                                            format  );
        //Return false if we have relevant errors
        if (res.ec == std::errc::invalid_argument)
        {
            return false;
        }
        else if (res.ec == std::errc::result_out_of_range)
        {
            return false;
        }

        //Should we perform additional/different checks for scientific numbers?

        //Check to see if we have more than one decimal point (Only can have one decimal point max)
        char point = std::use_facet< std::numpunct<char> >(std::cout.getloc()).decimal_point();
        if(stevensStringLib::findAll(str, point).size() > 1)
        {
            return false;
        }
        // @note - The following checks the std::string to see if it has more precision than what the computer can handle. Should this be included?
        //
        // //Check to see if the double we are converting is too precise to be a long double (Cannot have numbers that are too precise)
        // if(stevensStringLib::contains(str, point))
        // {
        //     std::vector<std::string> wholeAndDecimalParts = stevensStringLib::separate(str, point, false);
        //     if( wholeAndDecimalParts[1].length() > std::numeric_limits<long double>::digits10 )
        //     {
        //         //Erase a number of characters from the front of the decimal part of the string. If anything past that point contains anything other than zero, return false.
        //         std::string digitsPastPrecisionLimit = stevensStringLib::eraseCharsFromStart(wholeAndDecimalParts[1], std::numeric_limits<long double>::digits10);
        //         if(!stevensStringLib::containsOnly(digitsPastPrecisionLimit, "0"))
        //         {
        //             return false;
        //         }
        //     }
        // }

        //All checks have been passed! The number must be a floating point number
        return true;
    }


    /**
     * @brief Given a string, check to see if it represents a number in standard notation.
     * 
     * Useful to check numbers that may cause overflow or underflow when checked with isInteger 
     * or may be too precise to be checked with isFloat.
     * 
     * Example: 
     * isStandardNumber("-214748364721474836472147483647.123123123123123") == true
     * isStandardNumber("2.5e2") == false
     * 
     * @param str - The std::string we are checking to see if it represents a number in standard notation.
     * @retval bool - True if str represents a number in standard notation. False if str does not represent a number in standard notation.
     */
    inline bool isStandardNumber(   const std::string_view & str  )
    {
        //If our std::string is empty, return false
        if(str.empty())
        {
            return false;
        }
        //If we have a std::string of length 1, just check to see if the single character is a digit
        else if(str.length() == 1)
        {
            return std::isdigit(str[0]);
        }
        //Get the decimal point for our locale
        char point = std::use_facet< std::numpunct<char> >(std::cout.getloc()).decimal_point();
        bool seenDecimalPoint = false;
        bool seenNonZeroDigit = false;
        //Otherwise, iterate through all of the characters in the std::string and examine each one
        for(int i = 0; i < str.length(); i++)
        {
            switch(i)
            {
                //Check to see if the first character in the std::string is a sign. We allow this!
                case 0:
                    if(str[i] == '-' || str[i] == '+')
                    {
                        continue;
                    }
                default:
                    //Check to see if the character is a decimal point
                    if(str[i] == point)
                    {
                        if(!seenDecimalPoint)
                        {
                            seenDecimalPoint = true;
                        }
                        //Numbers in standard notation only contain a single decimal point, so we return false.
                        else
                        {
                            return false;
                        }
                    }
                    //Check to see if the character is a numerical digit
                    else if(!std::isdigit(str[i]))
                    {
                        //If we have a character that's not a numerical digit which is not a decimal point or negative sign, it's not in standard notation. Return false.
                        return false;
                    }
                    //Check to see if the digit is nonzero
                    else if(str[i] != '0')
                    {
                        seenNonZeroDigit = true;
                    }
                    break;
            }
        }

        if((!seenNonZeroDigit) && (stevensStringLib::startsWith(str, "+") || stevensStringLib::startsWith(str, "-")))
        {
            //000.000 should not be written with a + or - sign out front in standard notation.
            return false;
        }

        //We've made it past all of the checks by this point, so we must have a std::string representing a number in standard notation.
        return true;
    }


    /**
     * @brief Given a string, check to see if it represents a number in scientific notation.
     * 
     * Useful to check numbers that may cause overflow or underflow before they are checked by checked with isInteger 
     * or may be too precise to be checked with isFloat. Essentially, this function checks to see 
     * if you have a floating point type number on the left side of a std::string divided by an x,X,*,e, 
     * or an E, and either a 10^n or n on the right side.
     * 
     * Example:
     * isScientificNumber(3.521x10^3) == true
     * isScientificNumber(4.68E4) == true
     * isScientificNumber(9001) == false
     * 
     * 
     * @param str - The std::string we are checking to see if it represents a number in standard notation.
     * @retval bool - True if the std::string represents a number in scientific notation. False if the std::string does NOT represent a number in scientific notation.
     */
    inline bool isScientificNumber( const std::string_view & str )
    {
        //If our std::string is empty, return false
        if(str.empty())
        {
            return false;
        }
        //Get the decimal point for our locale
        char point = std::use_facet< std::numpunct<char> >(std::cout.getloc()).decimal_point();
        bool seenDecimalPoint = false;
        //Read in the decimal part of the std::string
        std::string decimalPart;
        long long int endOfDecimalPartIndex = -1;
        for(int i = 0; i < str.length(); i++)
        {
            //Check to see if we've found the character that indicates the end of our decimal part
            if(  str[i] == 'x' ||
                 str[i] == 'X' ||
                 str[i] == '*' ||
                 str[i] == 'e' ||
                 str[i] == 'E')
            {
                endOfDecimalPartIndex = i;
                break;
            }
            decimalPart += str[i];
        }
        //If we got to the end of the std::string without assigning endOfDecimalPartIndex, return false, as there must be no exponent part.
        if(endOfDecimalPartIndex == -1)
        {
            return false;
        }
        //Check for the validity of the decimal part
        if(!isStandardNumber(decimalPart))
        {
            return false;
        }
        //Make sure that we haven't reached the end of the std::string already
        if(endOfDecimalPartIndex == (str.length()-1))
        {
            //Looks like we only have a decimal part and an 'x','X','*','e', or an 'E'.
            return false;
        }
        //Get the other part of the potential scientific number
        std::string tenToThePowerPart;
        tenToThePowerPart = str.substr(endOfDecimalPartIndex + 1);
        //Based on the endOfDecimalPartChar, decide how to parse the tenToThePowerPart should be parsed
        if( str[endOfDecimalPartIndex] == 'x' ||
            str[endOfDecimalPartIndex] == 'X' ||
            str[endOfDecimalPartIndex] == '*' )
        {
            //We are expecting to see a 10^ and an integer
            if(tenToThePowerPart.length() < 4)
            {
                //The tenToThePower part is too short.
                return false;
            }
            if(!stevensStringLib::startsWith(tenToThePowerPart, "10^"))
            {
                //We don't have a "10^" included in our tenToThePowerPart, so it can't be scientific notation.
                return false;
            }
            //Now the rest of the tenToThePower part after 10^ must be an integer
            if(!stevensStringLib::isInteger(tenToThePowerPart.substr(3)))
            {
                //The rest of the tenToThePower part is not a valid integer
                return false;
            }
        }
        else if(    str[endOfDecimalPartIndex] == 'e' ||
                    str[endOfDecimalPartIndex] == 'E'   )
        {
            //We are expecting to read an integer
            if(!stevensStringLib::isInteger(tenToThePowerPart))
            {
                //The rest of the tenToThePower part is not a valid integer
                return false;
            }
        }

        //All checks have been passed. The number is in scientific notation!
        return true;
    }


    /**
     *  Detects if a std::string consists of only numeric characters, and potentially a 
     *  decimal point and leading negative sign.
     *
     *  @param str - The std::string we are checking to see if it represents a number.
     *  
     *  @retval bool - True if the std::string represents a number. False if otherwise.
     *    
     */
    inline bool isNumber(  const std::string_view & str   )
    {
        //Method 1: Check for standard integer/floating point notation
        if(stevensStringLib::isStandardNumber(str))
        {
            return true;
        }
        //Method 2: Check for scientific notation
        if(stevensStringLib::isScientificNumber(str))
        {
            return true;
        }

        return false;
    }


    /**
     * Takes in a std::string and checks to see if it is a representation of the word "true" or a std::string
     * representing a non-zero number. In those cases, return a true bool. In all other cases, return false. 
     * 
     * @param str - A std::string we are converting to a bool.
     * 
     * @retval bool - True if str is a form of the word true or 0, and false otherwise.
    */
    inline bool stringToBool( const std::string & str )
    {
        if( toUpper(str) == "TRUE")
        {
            return true;
        }
        else if( isNumber(str) )
        {
            return std::stold(str);
        }
        return false;
    }


    /**
     * Converts a boolean value to a std::string value. 
     * 
     * Credit to OJ and Igor Ganapolsky: https://stackoverflow.com/a/29798/16511184
     * 
     * @param input - The boolean value we wish to convert to a string.
     * 
     * @retval bool - The boolean value represented as a string.
     */
    inline std::string boolToString( const bool input  )
    {
        return input ? "true" : "false";
    }


    /**
     * Given a std::string and integer X, erase (trim) X characters from both the beginning and end of the string.
     * 
     * @param str - A std::string we would like to trim the characters from.
     * @param charsToTrim - The number of characters to trim from the beginning and end of the string.
     * 
     * @retval std::string - A modified version of the string str, with a number characters from both the beginning and end of the 
     *         std::string trimmed off equal to charsToTrim.
     */
    inline std::string trim(    const std::string & str,
                                const unsigned int charsToTrim   )
    {
        //If we have a charsToTrim value greater than half the the length of the input string, we return an empty std::string
        if(charsToTrim >= (str.length()/2))
        {
            return "";
        }
        
        return str.substr(charsToTrim, (str.length() - (charsToTrim * 2)));
    }


    /**
     * Removes all tabs, spaces, newlines, and anything else from a std::string that is defined as whitespace in the current locale.
     * 
     * Learn what is defined as whitespace: https://en.cppreference.com/w/cpp/string/byte/isspace
     * Credit to Michael Steller: https://stackoverflow.com/questions/83439/remove-spaces-from-stdstring-in-c
     * 
     * @param str - The std::string from which we wish to remove all the whitespace from.
     * 
     * @retval std::string - The input string but with all of the whitespace removed
     */
    inline std::string removeWhitespace( std::string str )
    {
        str.erase(std::remove_if(str.begin(), str.end(), [](unsigned char x) { return std::isspace(x); }), str.end());
        return str;
    }


    /**
     * @brief Does the work step for mapifyString and unordered_mapifyString.
     * 
     * This function does not need to be directly called, instead, please use
     * mapifyString() and unorderedMapifyString()
     */
    template<typename T>
    inline T mapifyStringHelper(    T & map,
                                    const std::string_view & str,
                                    const std::string_view & keyValueSeparator,
                                    const std::string_view & pairSeparator   )
    {

        //Separate the pairs
        std::vector<std::string> keysAndValues = stevensStringLib::separate(str,pairSeparator);

        //Separate the keys and values
        std::vector<std::string> keyAndValue; 
        for(int i = 0; i < keysAndValues.size(); i++)
        {
            keyAndValue = stevensStringLib::separate(keysAndValues[i], keyValueSeparator);
            /*if(keyAndValue.size() == 0)
            {
                //No keys or values found, skip
                continue;
            }
            else */if(keyAndValue.size() == 1)
            {
                //Insert a key with an empty value
                map[keyAndValue[0]] = "";
            }
            else if(keyAndValue.size() >= 2)
            {
                //Insert the key value pair into the map (only the first two elements)
                map[keyAndValue[0]] = keyAndValue[1];
            }
        }

        return map;
    }


    /**
     * TODO: Problem!!! Data could potentially contain separator strings. We need to prevent this, possibly by requiring JSON formatting?
     * 
     * Given an input string str that can represent a map<std::string,std::string, take two separator strings and 
     * separate the pairs from eachother, and the keys and values from each other. Then
     * insert each key value pair into a std::map<std::string,std::string> object.
     * 
     * @param str - The string we would like to convert into a map<std::string,std::string>.
     * @param keyValueSeparator - The std::string in str using to separate keys from values.
     * @param pairSeparator - The std::string in str we are using separate pairs.

     * @retval std::map - A map object of string-string key-value pairs.
    */
    inline std::map<std::string,std::string> mapifyString(  const std::string_view & str,
                                                            const std::string_view & keyValueSeparator = ":",
                                                            const std::string_view & pairSeparator = ",")
    {
        std::map<std::string,std::string> map;
        return mapifyStringHelper( map, str, keyValueSeparator, pairSeparator);
    }


    /**
     * Variant of mapifyString that works for std::unordered_maps 
    */
    inline std::unordered_map<std::string,std::string> unorderedMapifyString(   const std::string_view & str,
                                                                                const std::string_view & keyValueSeparator = ":",
                                                                                const std::string_view & pairSeparator  = ","    )
    {
        std::unordered_map<std::string,std::string> unordered_map;
        return mapifyStringHelper( unordered_map, str, keyValueSeparator, pairSeparator);
    }


    /**
     * Given an map or unordered_map of strings, turn it into a std::string of keys and values paired together, separated by delimiting characters.
     * 
     *  @param map - Th map or unordered_map with std::string keys and values which we intend to turn into a string.
     *  @param keyValueSeparator - The std::string that separates keys from their values in the returned string.
     *  @param pairSeparator - The std::string that separates key-value pairs in the returned string.
     * 
     *  @retval std::string - The all contents of the unordered map turned into a string list of separated key-value pairs.
    */
    template<typename T>
    inline std::string stringifyMap(    const T & map,
                                        const std::string_view & keyValueSeparator = ":",
                                        const std::string_view & pairSeparator =     "," )
    {
        std::string stringifiedMap = "";
        //Iterate through the unordered map, appending each pair to the std::string
        for(const auto & [key,value] : map )
        {
            if(!stringifiedMap.empty())
            {
                stringifiedMap += pairSeparator;
            }
            stringifiedMap += key;
            stringifiedMap += keyValueSeparator;
            stringifiedMap += value;
        }
        return stringifiedMap;
    }


    /**
     * Given a string, count how many lines are in that std::string and return the integer count.
     * 
     * Solution from: https://stackoverflow.com/questions/3482064/counting-the-number-of-lines-in-a-text-file
     * 
     * TODO: Concerned with line counting problems presented here: https://stackoverflow.com/a/843484/16511184
     *       This function counts only newline characters, not all of the ways new lines can indicated via characters.
     * 
     * @param str - The std::string which we wish to count the number of lines of.
     * 
     * @retval int - The integer count of the number of lines that the std::string str has.
    */
    inline unsigned long long int countLines(const std::string_view & str)
    {
        return std::count(str.begin(), str.end(), '\n');
    }


    /**
     * Given the path to a file, count how many lines are in the file and return the integer count.
     * 
     * @param filePath - The path to the file we want to count the number of lines of.
     * 
     * @retval int - The integer number of lines that the file contains.
    */
    inline int countFileLines(const std::string & filePath)
    {
        //Create an input stream from the file we are trying to print
        std::ifstream input_file(filePath);
        if (!input_file.is_open())
        {
            //Error if we cannot successfully print the file
            throw std::invalid_argument("Error, could not find file: " + filePath);
        }
        //Store the text content of the file in a std::string
        std::string fileContent = std::string((std::istreambuf_iterator<char>(input_file)), std::istreambuf_iterator<char>());
        input_file.close();

        return countLines(fileContent);
    }


    /**
     * Given a std::string and a maximum display width (in terminal columns), wrap the text by
     * adding newlines between words so it fits within that width.
     *
     * Wraps by display width, not byte count or codepoint count - a line of CJK/fullwidth text
     * wraps at the correct on-screen column instead of overflowing by up to 2x (each such
     * codepoint occupies 2 terminal columns). Plain ASCII content wraps identically to before,
     * since codepoint count, byte count, and display width all coincide for it.
     *
     * @param str - The std::string which we wish to wrap to a certain width.
     * @param wrapWidth - The maximum display width (terminal columns) of every wrapped line
     *                    after the first.
     * @param firstLineWidth - The maximum display width of only the very first wrapped segment,
     *                         for callers continuing text onto an already-partially-filled row
     *                         (e.g. printing several differently-styled pieces on the same visual
     *                         line - see stevensTerminal's curses_wwrap_withTokens()). Pass
     *                         std::string::npos (the default) to use wrapWidth for every line,
     *                         including the first - the ordinary case of starting at a fresh line.
     *
     * @retval std::string - A modified version of the parameter str, with newlines added to it so
     *         that it fits within the given display width.
    */
    inline std::string wrapToWidth(     const std::string & str,
                                        size_t wrapWidth,
                                        size_t firstLineWidth = std::string::npos   )
    {
        //If we have a wrapWidth of zero, we can't fit anything in a column of size zero. Return the empty string.
        if(wrapWidth == 0)
        {
            return "";
        }
        if(firstLineWidth == std::string::npos)
        {
            firstLineWidth = wrapWidth;
        }

        std::istringstream in(str);
        std::string line;
        std::string output = "";
        int numberOfLines = countLines(str);
        int currLineNum = 0;
        bool firstSegment = true;

        while(getline(in,line))
        {
            while(!line.empty())
            {
                size_t budget = firstSegment ? firstLineWidth : wrapWidth;
                firstSegment = false;

                detail::WrapCut cut = detail::findWrapCut(line, budget);
                //If the whole remainder of the line fits, output it as-is and we're done with this line
                if(cut.segmentEnd == line.length() && cut.nextStart == line.length())
                {
                    output += line;
                    break;
                }
                //Otherwise, output the piece that fits and continue with what's left
                output += line.substr(0, cut.segmentEnd) + "\n";
                line = line.substr(cut.nextStart);
            }
            // An explicit line break ends any mid-row continuation, so it should reset the
            // budget to the full wrapWidth - but an empty line (e.g. str starts with '\n')
            // never enters the loop above to do that reset itself. Force it here too, or the
            // next real line still budgets against the stale, already-crossed firstLineWidth.
            firstSegment = false;
            currLineNum++;
            //Add a new line when printing the next line from the std::string
            output += "\n";
        }

        return output;
    }


    /**
     * Return the number of Unicode codepoints (characters) in a UTF-8 encoded std::string.
     *
     * Naming convention used throughout stevensStringLib: length() (std::string's own) means byte
     * count; charCount() means codepoint (character) count. A single multi-byte character (Cyrillic,
     * CJK, box-drawing glyphs, etc.) counts as 1 here, not 2-4 like it would under length(). Streams
     * over str counting codepoint boundaries directly (utf8::distance()) rather than materializing a
     * std::u32string - this only needs a single linear pass, no random access. Backed by utf8cpp,
     * which throws utf8::invalid_utf8 on malformed input rather than silently miscounting.
     *
     * @param str - A UTF-8 encoded std::string.
     *
     * @retval size_t - The number of codepoints (characters) in str.
    */
    inline size_t charCount(const std::string_view & str)
    {
        return utf8::distance(str.begin(), str.end());
    }


    /**
     * Return the display width (in terminal columns) of a single line of UTF-8 encoded text.
     *
     * Codepoint count (charCount()) is not the same as display width: most characters (Latin,
     * Cyrillic, etc.) occupy 1 terminal column, but CJK/fullwidth characters occupy 2, and combining
     * marks occupy 0. This sums each codepoint's actual column width via utf8proc_charwidth() (the
     * Unicode East Asian Width property), so a 5-codepoint CJK string correctly reports width 10, not
     * width 5.
     *
     * Like POSIX wcswidth(), this is only defined for a single line: throws if str contains a line
     * break (LF, CR, or the Unicode line/paragraph separators), the same way wcswidth() returns -1
     * (undefined) rather than silently summing across line breaks as if they were printable content.
     * Split multi-line text into individual lines and call this per line.
     *
     * @param str - A single line of UTF-8 encoded text (no embedded line breaks).
     *
     * @retval size_t - The number of terminal columns str would occupy when displayed.
     * @throws std::invalid_argument if str contains a line break.
    */
    inline size_t lineDisplayWidth(const std::string_view & str)
    {
        size_t width = 0;
        auto it = str.begin();
        const auto end = str.end();
        while(it != end)
        {
            utf8::utfchar32_t codepoint = utf8::next(it, end);
            if(codepoint == U'\n' || codepoint == U'\r' || codepoint == 0x2028 || codepoint == 0x2029)
            {
                throw std::invalid_argument(
                    "stevensStringLib::lineDisplayWidth() error: str contains a line break - "
                    "lineDisplayWidth() is only defined for a single line (matching POSIX wcswidth()'s "
                    "single-line contract). Split multi-line text into individual lines first.");
            }
            width += detail::codepointDisplayWidth(codepoint);
        }
        return width;
    }


    /**
     * Resize a UTF-8 encoded std::string by Unicode codepoint count rather than byte count - the
     * character-counting equivalent of std::string::resize().
     *
     * std::string::resize() truncates/pads by byte count, so on multi-byte content (Cyrillic, CJK,
     * box-drawing glyphs) it can both tear a character in half when truncating and pad to the wrong
     * displayed width when growing. This truncates/pads by codepoint instead, so the resulting string's
     * codepoint count always matches desiredLength exactly, with no torn characters.
     *
     * Named to parallel resizeToDisplayWidth() (its display-width-based sibling, right below).
     *
     * @param utf8Str - A UTF-8 encoded std::string to resize.
     * @param desiredLength - The desired number of codepoints (characters) in the result.
     * @param fillChar - The (single-byte) character to pad with if growing the string.
     *
     * @retval std::string - utf8Str resized to desiredLength codepoints.
    */
    inline std::string resizeToCodepoints( const std::string_view & utf8Str,
                                            size_t desiredLength,
                                            char fillChar = ' ' )
    {
        std::u32string codepoints = utf8::utf8to32(utf8Str);
        codepoints.resize(desiredLength, static_cast<char32_t>(static_cast<unsigned char>(fillChar)));
        return utf8::utf32to8(codepoints);
    }


    /**
     * Resize a UTF-8 encoded std::string to an exact display width (in terminal columns) rather
     * than codepoint count - the display-width-aware sibling of resizeToCodepoints().
     *
     * resizeToCodepoints() truncates/pads by codepoint count, so on double-width content (CJK,
     * fullwidth punctuation) the resulting string's actual on-screen width can differ from what
     * was asked for (e.g. resizing to 5 codepoints of CJK text yields 10 display columns, not 5).
     * This truncates/pads by display width instead, so the result occupies exactly desiredWidth
     * columns on screen - except in the edge case where a single leading double-width codepoint
     * alone exceeds desiredWidth, where it is still included rather than dropped entirely (a
     * glyph can't be half-truncated - same tradeoff documented on findWrapCut()).
     *
     * One function handles both directions (truncate OR pad) because callers laying out a fixed-
     * width column want "make this exactly N columns" as a single operation, not two functions
     * to pick between depending on the input's length.
     *
     * @param utf8Str - A UTF-8 encoded std::string to resize.
     * @param desiredWidth - The desired display width (terminal columns) of the result.
     * @param fillChar - The (single-byte, single-column) character to pad with if growing.
     * @param truncationSuffix - Appended when truncating (e.g. "..." or " (+3 more)"), so a cut-
     *                           off value reads as truncated rather than merely short. Ignored
     *                           when padding. Counted against desiredWidth: if the suffix alone
     *                           is as wide as desiredWidth, it's dropped and the cut falls back
     *                           to plain truncation rather than emitting only the suffix.
     *
     * @retval std::string - utf8Str resized to desiredWidth display columns.
    */
    inline std::string resizeToDisplayWidth(   const std::string_view & utf8Str,
                                                size_t desiredWidth,
                                                char fillChar = ' ',
                                                const std::string_view & truncationSuffix = "" )
    {
        size_t currentWidth = lineDisplayWidth(utf8Str);
        if(currentWidth > desiredWidth)
        {
            size_t suffixWidth = truncationSuffix.empty() ? 0 : lineDisplayWidth(truncationSuffix);
            if(suffixWidth >= desiredWidth)
            {
                size_t cutOffset = detail::truncateToDisplayWidth(utf8Str, desiredWidth);
                return std::string(utf8Str.substr(0, cutOffset));
            }
            size_t cutOffset = detail::truncateToDisplayWidth(utf8Str, desiredWidth - suffixWidth);
            return std::string(utf8Str.substr(0, cutOffset)) + std::string(truncationSuffix);
        }
        if(currentWidth < desiredWidth)
        {
            return std::string(utf8Str) + std::string(desiredWidth - currentWidth, fillChar);
        }
        return std::string(utf8Str);
    }


    /**
     * Decode a UTF-8 encoded std::string into a std::u32string, one element per Unicode codepoint.
     * Thin wrapper around utf8cpp's utf8::utf8to32() - named to match it directly.
     *
     * Intended for callers (e.g. stevensTerminal's word-wrap logic) that need to do several
     * character-position operations (length, rfind, substr) on the same string - decoding once and
     * working in std::u32string (where those operations are correct and native, no per-call wrapper
     * needed) is both simpler and cheaper than converting on every individual operation. Encode back
     * with utf32to8() before the string leaves the caller's function.
     *
     * @param utf8Str - A UTF-8 encoded std::string.
     *
     * @retval std::u32string - The same characters, one char32_t codepoint per element.
    */
    inline std::u32string utf8to32(const std::string_view & utf8Str)
    {
        return utf8::utf8to32(utf8Str);
    }


    /**
     * Encode a std::u32string (one Unicode codepoint per element) into a UTF-8 encoded std::string.
     * Thin wrapper around utf8cpp's utf8::utf32to8() - named to match it directly. The inverse of
     * utf8to32() - see that function's doc comment.
     *
     * @param utf32Str - A std::u32string of Unicode codepoints.
     *
     * @retval std::string - The same characters, UTF-8 encoded.
    */
    inline std::string utf32to8(const std::u32string_view & utf32Str)
    {
        return utf8::utf32to8(utf32Str);
    }


    /**
     * Decode a UTF-8 encoded std::string into a std::u16string (UTF-16), one std::u16string element
     * per UTF-16 code unit (not per codepoint - characters outside the Basic Multilingual Plane are
     * represented as a surrogate pair, i.e. two elements, same as UTF-16 itself). Thin wrapper
     * around utf8cpp's utf8::utf8to16() - named to match it directly, mirroring utf8to32()'s
     * pattern for a different target format.
     *
     * For clients that need to interoperate with an API that natively works in UTF-16 (e.g. a
     * Windows wide-string API, or another library's UChar-based buffer) - stevensStringLib's own
     * functions all take/return UTF-8 std::string, so convert at this boundary rather than
     * threading an encoding parameter through every function (see charCount()'s naming convention
     * notes: UTF-8 std::string is this library's one internal canonical form).
     *
     * Operates on an already-in-memory std::u16string, not a raw byte buffer - no alignment or
     * byte-order ambiguity, since a std::u16string's char16_t elements are just numbers in memory,
     * native by construction. Decoding truly-untyped raw bytes of unknown/external UTF-16 byte
     * order (a file, a network stream) is a separate, harder problem this does not attempt to
     * solve - not implemented, since nothing in this codebase has that need yet.
     *
     * @param utf8Str - A UTF-8 encoded std::string.
     *
     * @retval std::u16string - The same characters, UTF-16 encoded.
    */
    inline std::u16string utf8to16(const std::string_view & utf8Str)
    {
        return utf8::utf8to16(utf8Str);
    }


    /**
     * Encode a std::u16string (UTF-16) into a UTF-8 encoded std::string. Thin wrapper around
     * utf8cpp's utf8::utf16to8() - named to match it directly. The inverse of utf8to16() - see
     * that function's doc comment.
     *
     * @param utf16Str - A std::u16string of UTF-16 code units.
     *
     * @retval std::string - The same characters, UTF-8 encoded.
    */
    inline std::string utf16to8(const std::u16string_view & utf16Str)
    {
        return utf8::utf16to8(utf16Str);
    }


    /**
     * Given a std::string and an integer representing an index, return a single character (which may be a
     * multi-byte UTF-8 codepoint, e.g. a box-drawing glyph) from the std::string by the process of circular
     * indexing.
     *
     * Circular indexing is performed by indexing over the std::string's Unicode codepoints from left to right.
     * Once the index exceeds the number of codepoints, we begin indexing again from the lefthand side of the
     * std::string and repeat the process until we stop at the final index. We return the character at
     * that final index.
     *
     * Example: circularIndex("Hello world!", 13) returns "e", as we loop around to 'H' at 12 and index one space further to reach 'e'.
     *
     * Indexes by codepoint (via utf8cpp's utf8::utf8to32()) rather than by byte, so a raw str[i % str.length()]
     * can't tear a multi-byte character (e.g. one byte of "═") in half.
     *
     * @param str - The std::string we are circularly indexing through.
     * @param i - The codepoint index of the std::string to circularly index to.
     *
     * @retval std::string - The (possibly multi-byte) UTF-8 character found in str that has been circularly indexed to at codepoint position i
    */
    inline std::string circularIndex(  const std::string_view & str,
                                        size_t i )
    {
        if(str.empty())
        {
            throw std::invalid_argument("str cannot be empty for circularIndex()");
        }

        std::u32string codepoints = utf8::utf8to32(str);
        char32_t codepoint = codepoints[i % codepoints.length()];
        return utf8::utf32to8(std::u32string_view(&codepoint, 1));
    }


    /**
     * Given a locale, return all of the whitespace characters for that locale in a string.
     * 
     * Credit to Nathan Oliver: https://stackoverflow.com/a/36311304/16511184
     * 
     * @param loc - The locale which we want to obtain a std::string of all whitespace characters for.
     * 
     * @retval std::string - A string of all whitespace characters defined in the given locale.
    */
    inline std::string getWhitespaceString(const std::locale & loc)
    {
        std::string whitespace;
        for (char ch = std::numeric_limits<char>::min(); ch < std::numeric_limits<char>::max(); ch++)
            if (std::isspace(ch, loc))
                whitespace += ch;
        // to avoid infinte loop check char max outside the for loop.
        if (std::isspace(std::numeric_limits<char>::max(), std::locale(loc)))
            whitespace += std::numeric_limits<char>::max();
        return whitespace;
    }


    /**
     * Remove all leading and trailing whitespace from a std::string (spaces, tabs, newlines, etc.), then return it.
     * 
     * Credit to GManNickG and Kef Schecter: https://stackoverflow.com/a/1798170
     * 
     * @param str - The std::string to remove all of the leading and trailing whitespaces from.
     * 
     * @retval std::string - str modified by removing all of its leading and trailing whitespaces.
    */
    inline std::string trimWhitespace( const std::string & str )
    {
        //Get a std::string of all of the whitespace characters in the current locale
        std::string whitespace = getWhitespaceString(std::locale(""));
        
        const auto strBegin = str.find_first_not_of(whitespace);
        if (strBegin == std::string::npos)
        {
            return ""; // no content
        }
            
        const auto strEnd = str.find_last_not_of(whitespace);
        const auto strRange = strEnd - strBegin + 1;

        return str.substr(strBegin, strRange);
    }


    //trimAllOf


    /**
     * Given a character c, convert it to a std::string.
     * 
     * @param c - The character we'd like to convert to a string.
     * 
     * @retval std::string - A string representing the character c.
    */
    inline std::string charToString( const char & c )
    {
        std::string s(1, c);
        return s;
    }


    /**
     * Erases all non-numeric characters from a std::string and returns it.
     * 
     * @param str - The std::string to release all non-numeric chars from.
     * 
     * @retval std::string - The string parameter we passed in, but all of its non-numeric characters removed from it.
    */
    inline std::string eraseNonNumericChars( std::string str )
    {
        str.erase(std::remove_if(str.begin(), str.end(), [](char c){ return !isdigit(c); }), str.end());
        return str;
    }


    /**
     * Reverses the order of a string's characters using std::reverse().
     * 
     * @param str - The std::string we would like to reverse.
     * 
     * @retval std::string - The reversed string.
    */
    inline std::string reverse( std::string str )
    {
        std::reverse(str.begin(),str.end());
        return str;
    }


    /**
     * Checks to see if a std::string is a palindrime or not (the reversed order of characters equals the original order of characters).
     * Note well that character case, spacing, and punctuation present in classic English palindromes like "A man, a plan, a canal, panama"
     * prevent them from being valid C++ palindromes with this function, as the reverse order of this exact std::string is "amanap ,lanac a ,nalp a ,nam A" is
     * not equivalent to the original order of characters.
     * 
     * Credit to Cubbi: https://stackoverflow.com/a/8362657/16511184
     * 
     * @param str - The std::string we would like to check.
     * 
     * @retval bool - true if str is a palindrome, false otherwise.
    */
    inline bool isPalindrome( const std::string & str )
    {
        return std::equal(str.begin(), str.begin() + str.size()/2, str.rbegin());
    }


    /**
     * @brief Given a std::string str, concatenate it onto an empty std::string a given amount of times x, creating a multiply-like effect.
     * 
     * @param str - The std::string we are multiplying.
     * @param x - The number of times to concatenate str onto the empty string.
     * 
     * @retval The empty std::string "" with str concatenated onto its righthand side x times.
     */
    inline std::string multiply(    const std::string_view str,
                                    const int x )
    {
        std::string multipliedString;
        for(int i = 0; i < x; i++)
        {
            multipliedString += str;
        }
        return multipliedString;
    }


    /**
    * @authors VikingOfValhalla, Jeff Stevens
    * 
    * @brief Formats a std::string by replacing format braces with strings stored within a vector.
    * 
    * Example:
    * std::string testing = stevensStringLib::format({"testing {0}{1}", "1", "This is another test"});
    * //testing == "testing 1 This is another test"
    * 
    * @param str - The std::string that we'd like to replace the contents of formatted braces with.
    * @param replaceStrs - A vector containing all of the strings that we'd like to replace str's format braces with in order.
    * 
    * @retval Str modified with the replacements made of its format braces.
    */
    inline std::string format( std::string str,
                        const std::vector<std::string> & replaceStrs,
                        const char & openingFormatBrace = '{',
                        const char & closingFormatBrace = '}'   ) 
    {
        size_t startPos = 0; //The position in the std::string of the opening brace we find
        size_t endPos = 0; //The position in the std::string of the closing brace we find
        std::string braceContents; //Contents of the formatting braces that we find
        size_t replaceIndex = 0; //The index of the replaceStrs vector that we'll use to replace a format-braced substring

        //Look for an opening format brace
        while ((startPos = str.find(openingFormatBrace, startPos)) != std::string::npos)
        {
            //When we find an opening format brace, look for the closing format brace
            endPos = str.find(closingFormatBrace, startPos);
            if (endPos != std::string::npos)
            {
                //Check to see what's inside the formatting braces
                braceContents = str.substr(startPos + 1, endPos - startPos - 1);
                if(!isNumber(braceContents))
                {
                    //If it's not a number, move on
                    startPos++;
                    continue;
                }
                //Find the correct replaceStr from our vector to replace the format-braced substring
                replaceIndex = std::stoi(braceContents);
                if ( (replaceIndex < replaceStrs.size()) && (replaceIndex >= 0) )
                {
                    //Make the replacement
                    str.replace(startPos, endPos - startPos + 1, replaceStrs[replaceIndex]);
                    startPos += replaceStrs[replaceIndex].size();
                }
                else
                {
                    //If the index of replaceStrs does not exist to replace the current format-braced substring, skip it.
                    startPos++;
                }
            }
            //If we can't find a closing format brace, stop executing the function, as we know there won't be any more replacements we can make
            else
            {
                break;
            }
        }

        return str;
    }


    /**
     * @brief Formats a std::string by replacing format braces with strings stored within a map. Variant of the vector-based 
     * format, where the values of the substrings within format braces are keys of a map parameter, and their replacements
     * are the respective values of those keys.
     * 
     * Example:
     * std::string formattedString = stevensStringLib::format( "{greeting}, {addressee}. {question}?", {    {"greeting",    "howdy"     }
     *                                                                                                      {"addressee",   "pardner"   }
     *                                                                                                      {"question",    "how are you today" }   }   );
     * //formattedString == "howdy, pardner. how are you today?"
     * 
     * @param str The std::string we are replacing the format brace enclosed substrings of.
     * @param formatStrMap A map of strings containing keys, which correspond to the the brace-enclosed substrings, and values which will replace their matching brace-enclosed substrings.
     * @param openingFormatBrace The character marking the beginning of a brace-enclosed substring.
     * @param closingFormatBrace The character marking the end of a brace-enclosed substring.
     * 
     * @retval str modified with the replacements made of its format braces.
     */
    inline std::string format( std::string str,
                        const std::unordered_map<std::string, std::string> & formatStrMap,
                        const char & openingFormatBrace = '{',
                        const char & closingFormatBrace = '}'   )
    {
        //Check to see if we actually need to make any formatted replacements before we begin
        if( str.empty() || formatStrMap.empty() )
        {
            return str;
        }

        size_t startPos = 0; //The position in the std::string of the opening brace we find
        size_t endPos = 0; //The position in the std::string of the closing brace we find
        std::string braceContents = ""; //Contents of the formatting braces that we find
        std::string replaceStr = ""; //The string we are replacing format braced content with

        //After we confirm that we need to make formatted replacements, begin looking for an opening brace
        while ((startPos = str.find(openingFormatBrace, startPos)) != std::string::npos)
        {
            //When we find an opening format brace, look for the closing format brace
            endPos = str.find(closingFormatBrace, startPos);
            if (endPos != std::string::npos)
            {
                //Get the contents of the formatting braces we found
                braceContents = str.substr(startPos + 1, endPos - startPos - 1);
                //Can't use umap.contains() in C++17, so we're just going around that by using count instead
                if(formatStrMap.count(braceContents) >= 1)
                {
                    //Make the replacement
                    replaceStr = formatStrMap.at(braceContents);
                    str.replace(startPos, endPos - startPos + 1, replaceStr);
                    startPos += replaceStr.size();
                }
                else
                {
                    //If we can't find the brace contents in the formatStrMap, then continue onto to the next chars
                    startPos++;
                }
            }
            //If we can't find a closing format brace, stop executing the function, as we know there won't be any more replacements we can make
            else
            {
                break;
            }
        }

        return str;
    }


    /**
     * @brief Replaces instances of a target substring in a given std::string with another substring of your choice.
     * 
     * Example: resultString = stevensStringLib::replaceSubstr( "Gee, this neighborhood sure seems safe!",
     *                                                          " ",
     *                                                          "BANG!" );
     * //resultString == "Gee,BANG!thisBANG!neighborhoodBANG!sureBANG!seemsBANG!safe!"
     * 
     * @param str The std::string we are replacing instances of the target substring within.
     * @param targetSubstr The substring we are replacing with replaceSubstr in str.
     * @param replaceSubstr The substring we are using to replace instances of targetSubstr.
     * @param quantity The number of times we wish to make replacements. By default, it replaces all occurrences of the target substring.
     * @param startFrom The side of the std::string we would like to begin making replacements from. By default, we begin from the left. Valid values are "left" and "right".
     */
    inline std::string replaceSubstr(  std::string str,
                                const std::string & targetSubstr,
                                const std::string & replaceSubstr,
                                size_t quantity = std::string::npos,
                                const std::string & startFrom = "left"  )
    {
        // If target is empty, return unchanged (cannot replace nothing)
        if(targetSubstr.empty()) {
            return str;
        }

        size_t replacementsMade = 0; //The number of replacements we have made so far in this function.
        size_t occurrencePosition; //The position a target substring is found in str.

        if(startFrom == "left")
        {
            size_t startingPosition = 0; //The position we will begin searching for target substrings at
            while(  replacementsMade < quantity  )
            {
                //Find an occurrence of the target substring
                occurrencePosition = str.find(targetSubstr, startingPosition);
                //If we found an occurrence of the target substring, replace it
                if(occurrencePosition != std::string::npos)
                {
                    str.replace(occurrencePosition, targetSubstr.size(), replaceSubstr);
                    startingPosition = occurrencePosition + replaceSubstr.size();
                    replacementsMade++;
                }
                //If we find no more occurrences of the targetSubtr, break out of this loop
                else
                {
                    break;
                }
            }
        }
        else if(startFrom == "right")
        {
            size_t startingPosition = std::string::npos;
            while(  replacementsMade < quantity  )
            {
                //Find an occurrence of the target substring
                occurrencePosition = str.rfind(targetSubstr, startingPosition);
                //If we found an occurrence of the target substring, replace it
                if(occurrencePosition != std::string::npos)
                {
                    str.replace(occurrencePosition, targetSubstr.size(), replaceSubstr);
                    startingPosition = occurrencePosition;
                    replacementsMade++;
                }
                //If we find no more occurrences of the targetSubtr, break out of this loop
                else
                {
                    break;
                }
            }
        }

        return str;
    }


    /**
     * @brief Given a floating point number num, remove trailing zeroes up to a certain point of
     *        given precision. Return the resulting number as a string.
     * 
     * @credit https://stackoverflow.com/a/57883193/16511184
     * 
     * @param num The number we are removing trailing zeroes from.
     * //@param precision The precision of the floating point number we eliminate trailing zeroes up to.
     * 
     * @return A std::string version of the parameter num with all of its trailing zeroes removed up until the given point of precision.
     */
    inline std::string eraseTrailingZeroes( const float & num   )
                                           // const int precision = 0   )
    {
        //First, convert num into a std::string
        std::string str = std::to_string(num);

        // Ensure that there is a decimal point somewhere (there should be)
        if(str.find('.') != std::string::npos)
        {
            // Remove trailing zeroes
            str = str.substr(0, str.find_last_not_of('0')+1);
            // If the decimal point is now the last character, remove that as well
            if(str.find('.') == str.size()-1)
            {
                str = str.substr(0, str.size()-1);
            }
        }

        return str;
    }


    /**
     * @brief  Given a std::string of delimited values (assumed to be comma-separated values, csvs), append a given value to the std::string of csvs.
     * 
     * @param csvs A std::string of values delimited by the parameter delimiter which we will add a value onto the end of
     * @param valueToAdd A std::string value to append to the end of csvs
     * @param delimiter The character delimiting the csvs string. ',' by default.
     * 
     * @retval None, but operates by reference to add value to the end of parameter csvs.
     */
    inline void csvAppend(  std::string & csvs,
                            const std::string & valueToAdd,
                            const char delimiter = ',')
    {
        //If csvs is empty, just set the value of csvs to the value to add, effectively appending it to nothing.
        if(csvs.empty())
        {
            csvs = valueToAdd;
            return;
        }
        //Otherwise, we add the delimiter character combined with the valueToAdd to the end of csvs
        csvs += delimiter + valueToAdd;
    }


    /**
     * @brief Given a string, randomly scramble the position of all of its characters.
     * 
     * @param str The std::string to scramble
     * 
     * @return A std::string with all of the same characters as str, but scrambled into a random order
     */
    inline std::string scramble(std::string str)
    {
        if(str.empty())
        {
            return str;
        }
        
        // Use Fisher-Yates shuffle algorithm for uniform randomness
        std::random_device rd;
        std::mt19937 gen(rd());
        
        for(size_t i = str.length() - 1; i > 0; --i)
        {
            std::uniform_int_distribution<size_t> dis(0, i);
            size_t j = dis(gen);
            std::swap(str[i], str[j]);
        }
        
        return str;
    }


    struct FloatToStringSettings
    {
        bool removeTrailingZeroes = true;
        int  precision            = 6;
    };

    /**
     * @brief Convert a floating-point number to a string, cut (not rounded) to `precision` digits after the decimal
     *        point.
     *
     * Cuts the number's visual representation -- the shortest decimal that reads back as the same float, as
     * std::to_chars gives it -- not its raw binary value, so the digits are the ones you'd write: 0.7f is stored as
     * 0.69999998 but cuts to "0.7", not "0.6". Round first (e.g. formatPercent()) where the nearest value is wanted.
     *
     * Controlled by FloatToStringSettings:
     *   removeTrailingZeroes (default true)  — strip trailing zeros and bare decimal point
     *   precision            (default 6)     — most digits kept after the decimal point
     *
     * Examples with defaults:
     *   floatToString(12.0)      → "12"
     *   floatToString(12.001000) → "12.001"
     *   floatToString(6.100)     → "6.1"
     *
     * Examples with fixed precision:
     *   floatToString(12.4442f, {.precision = 2})                             → "12.44"
     *   floatToString(15.99002f, {.precision = 1})                            → "15.9"
     *   floatToString(2.1f,  {.removeTrailingZeroes = false, .precision = 2}) → "2.10"
     *   floatToString(0.01f, {.removeTrailingZeroes = false, .precision = 2}) → "0.01"
     */
    inline std::string floatToString(const float& value, FloatToStringSettings settings = {})
    {
        const size_t precision = static_cast<size_t>(std::max(settings.precision, 0));

        // The float's visual representation: the shortest fixed-notation decimal that reads back as this value
        char buffer[64];
        const std::to_chars_result converted = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed);
        std::string result(buffer, converted.ptr);

        // Cut to `precision` digits after the point, or pad with zeroes up to it
        size_t point = result.find('.');
        if (point == std::string::npos)
        {
            point = result.size();
            result += '.';
        }
        const size_t digitsAfterPoint = result.size() - point - 1;
        if (digitsAfterPoint > precision)
        {
            result.erase(point + 1 + precision);
        }
        else
        {
            result.append(precision - digitsAfterPoint, '0');
        }
        if (result.back() == '.')
        {
            result.pop_back();
        }

        if (settings.removeTrailingZeroes && result.find('.') != std::string::npos)
        {
            result.erase(result.find_last_not_of('0') + 1, std::string::npos);
            if (result.back() == '.')
                result.pop_back();
        }

        // A small negative value cut to zero keeps its sign ("-0.0", or "-0" once stripped) -- zero has no sign
        if (result.find_first_not_of("-0.") == std::string::npos && result.front() == '-')
        {
            result.erase(0, 1);
        }

        return result;
    }

    /**
     * @brief Format a fraction as a percentage: multiplied by 100, rounded to `precision` decimal places (to nearest,
     *        exact halves away from zero), with insignificant trailing zeroes (and a bare decimal point) dropped, then
     *        a "%" appended.
     *
     * Rounds rather than cuts, so a fraction stored just below a whole percentage (53/100 is stored as 0.52999997f)
     * still shows that percentage, and 12.5% shows as "13%". Adds no "+" sign -- callers showing signed changes
     * prepend it.
     *
     * Examples:
     *   formatPercent(0.53f)          → "53%"
     *   formatPercent(2.0f / 3.0f)    → "67%"
     *   formatPercent(2.0f / 3.0f, 1) → "66.7%"
     *   formatPercent(0.125f, 1)      → "12.5%"
     *   formatPercent(0.0004f, 2)     → "0.04%"
     *   formatPercent(-0.25f)         → "-25%"
     *
     * @param fraction The value as a fraction of one (0.53 for 53%)
     * @param precision The most decimal places to show (default 0: rounded to the nearest whole percentage point)
     */
    inline std::string formatPercent(float fraction, int precision = 0)
    {
        // Round here (floatToString() only cuts), in double so the scaling adds no error of its own
        const double scale = std::pow(10.0, std::max(precision, 0));
        const double percent = std::round(static_cast<double>(fraction) * 100.0 * scale) / scale;
        return floatToString(static_cast<float>(percent), {.removeTrailingZeroes = true, .precision = precision}) + "%";
    }
}

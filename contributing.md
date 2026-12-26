# Pull Requests

Please open an issue discussing potential bugfixes or feature requests instead. Pull requests are welcome, but they may be refused in case of repo owner time constraints or code quality.

## Product naming and compatibility

`SDRIAK` is the product name and must be used in user-visible text, packaging,
documentation that describes the current application, and new externally visible
identifiers. Legacy `sdrpp` identifiers are retained only where required for ABI,
configuration, Android package, plugin, or upstream compatibility. Do not rename
those compatibility identifiers without an explicit migration plan.

## Code conventions

* **Members:** private and protected data members take an `m_` prefix
  (`m_charSpace`), never a trailing `_`. Keep classes as private as possible
  and give outside readers `const` getters. Constants private to one class are
  `static constexpr` members with descriptive names (`kMinGapDits`).
  Single-line method bodies stay inside the class declaration. A struct plus
  free functions that take it as the first argument becomes a class.
* **Formatting:** 4-space indentation, `//` comments, no trailing whitespace.
  The file header (attribution and licence) keeps the `/* … */` form of the
  file it came from.
* **Threads:** prefer non-blocking hand-over: atomics or short mutex-guarded
  reads for shared values, posts to the UI dispatcher for state changes. Don't
  make one thread wait for another when a non-blocking design works. The rules
  are in [doc/design/threading.md](doc/design/threading.md).
* **Line endings:** many files ported from other forks have a CRLF licence
  header and LF bodies. Keep each file's existing line endings; editors and
  scripts that normalise them turn the whole header into diff noise. Compare
  the carriage-return count with `git show HEAD:<path>` before committing.
* **Third-party plugins:** don't copy a plugin's own `CMakeLists.txt`. Write a
  minimal one like the in-tree modules (`decoder_modules/m17_decoder/`):
  `SRC`, `include(${SDRPP_MODULE_CMAKE})`, then only what the plugin needs.
  Upstream plugins install to `lib/sdrpp/plugins`, where SDRIAK doesn't look,
  so a verbatim copy builds and then silently never loads; hand-written
  compiler flags also bypass `SDRPP_MODULE_COMPILER_FLAGS`.

## Documentation conventions

* **Current state only:** comments and design documents describe the code as
  it is. No "used to", "previously", "FIXED", struck-through items or dated
  change notes; git holds the history. State a constraint as a present-tense
  rule ("must not X, because Y"). Upstream SDR++ appears only as a brief
  comparison figure; the list of upstream defects fixed here is
  [doc/upstream-bugs-fixed.md](doc/upstream-bugs-fixed.md).
* **Measurements:** every number in a table carries its unit (`0.41 ms/s`,
  `13.4 kB/s`), and a table says what was measured, what calculated and what
  assumed.
* Layout and naming of `doc/`: [doc/README.md](doc/README.md).

## Band Frequency Allocation 

Please follow this guide to properly format the JSON files for custom radio band allocation identifiers.

```json
{
    "name": "Short name (has to fit in the menu)",
    "country_name": "Name of country or area, if applicable (Use '--' otherwise)",
    "country_code": "Two letter country code, if applicable (Use '--' otherwise)",
    "author_name": "Name of the original/main creator of the JSON file",
    "author_url": "URL the author wishes to be associated with the file (personal website, GitHub, Twitter, etc)",
    "bands": [ 
        // Bands in this array must be sorted by their starting frequency
        {
            "name": "Name of the band",
            "type": "Type name ('amateur', 'broadcast', 'marine', 'military', or any type declared in config.json)",
            "start": 148500, //In Hz, must be an integer
            "end": 283500 //In Hz, must be an integer
        },
        {
            "name": "Name of the band",
            "type": "Type name ('amateur', 'broadcast', 'marine', 'military', or any type declared in config.json)",
            "start": 526500, //In Hz, must be an integer
            "end": 1606500 //In Hz, must be an integer
        }    
    ]
}
```

## Color Maps

Please follow this guide to properly format the JSON files for custom color maps.

```json
{
    "name": "Short name (has to fit in the menu)",
    "author": "Name of the original/main creator of the color map",
    "map": [
        // These are the color codes, in hexadecimal (#RRGGBB) format, for the custom color scales for the waterfall. They must be entered as strings, not integers, with the hashtag/pound-symbol proceeding the 6 digit number. 
        "#000020",
        "#000030",
        "#000050",
        "#000091",
        "#1E90FF",
        "#FFFFFF",
        "#FFFF00",
        "#FE6D16",
        "#FE6D16",
        "#FF0000",
        "#FF0000",
        "#C60000",
        "#9F0000",
        "#750000",
        "#4A0000"
    ]
}
```

# JSON Formatting

The ability to add new radio band allocation identifiers and color maps relies on JSON files. Proper formatting of these JSON files is important for reference and readability. The following guides will show you how to properly format the JSON files for their respective uses.

**IMPORTANT: JSON File cannot contain comments, there are only in this example for clarity**

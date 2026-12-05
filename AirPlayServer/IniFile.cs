using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace AirPlayServer;

// A minimal INI file in UTF-8, compatible with files written by the Windows
// profile API. Section and key names are case-insensitive, as they are there.
// Whatever this app does not know about is kept when it saves: other sections
// and keys, comments, blank lines and anything before the first section.
internal sealed class IniFile
{
    private readonly string path;
    private readonly List<string> preamble = [];
    private readonly List<Section> sections = [];
    // What the file held when it was last read or written; null if unknown.
    private string? storedText;

    // Key is null for a line that is kept as it is: a comment, a blank line or
    // anything else that is not "key=value".
    private readonly record struct Line(string? Key, string Text);

    private sealed class Section(string name, string header)
    {
        public string Name { get; } = name;
        // As read, so that a comment after the name survives.
        public string Header { get; } = header;
        public List<Line> Lines { get; } = [];
    }

    private IniFile(string path)
    {
        this.path = path;
    }

    // The file exists but could not be read, so this one started out empty.
    public bool LoadFailed { get; private set; }

    public static IniFile Load(string path)
    {
        IniFile file = new(path);
        string[] lines;
        try
        {
            lines = File.Exists(path) ? File.ReadAllLines(path, Encoding.UTF8) : [];
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            file.LoadFailed = true;
            return file;
        }

        Section? current = null;
        foreach (string rawLine in lines)
        {
            string line = rawLine.Trim();
            if (line.StartsWith('[') && line.IndexOf(']') is int close and > 0)
            {
                current = new Section(line[1..close].Trim(), rawLine);
                file.sections.Add(current);
            }
            else if (current == null)
            {
                file.preamble.Add(rawLine);
            }
            else if (!line.StartsWith(';') && line.IndexOf('=') is int equals and > 0)
            {
                current.Lines.Add(new(line[..equals].Trim(), line[(equals + 1)..].Trim()));
            }
            else
            {
                current.Lines.Add(new(null, rawLine));
            }
        }
        file.storedText = file.Serialize();
        return file;
    }

    // The first match counts, as it does for the profile API.
    public string? Get(string section, string key)
    {
        foreach (Section candidate in sections)
        {
            if (IsNamed(candidate, section) && FindKey(candidate, key) is int index and >= 0)
            {
                return candidate.Lines[index].Text;
            }
        }
        return null;
    }

    // A null value removes the key.
    public void Set(string section, string key, string? value)
    {
        Section? first = null;
        foreach (Section candidate in sections)
        {
            if (!IsNamed(candidate, section))
            {
                continue;
            }
            first ??= candidate;
            if (value == null)
            {
                candidate.Lines.RemoveAll(line => IsKey(line, key));
            }
            else if (FindKey(candidate, key) is int index and >= 0)
            {
                candidate.Lines[index] = new(candidate.Lines[index].Key, SingleLine(value));
                return;
            }
        }
        if (value == null)
        {
            return;
        }
        if (first == null)
        {
            first = new Section(section, $"[{section}]");
            sections.Add(first);
        }
        // After the last key, ahead of blank lines or comments that close the section.
        first.Lines.Insert(first.Lines.FindLastIndex(line => line.Key != null) + 1, new(key, SingleLine(value)));
    }

    // Takes the current content as what the file holds, so that Save only
    // writes once something changes after this.
    public void MarkUnchanged()
    {
        storedText = Serialize();
    }

    // Does nothing if the file already holds this content. Otherwise the file
    // is replaced in one step, so a crash or a full disk cannot leave half of
    // it. Throws IOException or UnauthorizedAccessException.
    public void Save()
    {
        string text = Serialize();
        if (text == storedText)
        {
            return;
        }

        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        string temporary = path + ".tmp";
        bool replaced = false;
        try
        {
            using (FileStream stream = new(temporary, FileMode.Create, FileAccess.Write, FileShare.None))
            {
                stream.Write(new UTF8Encoding(false).GetBytes(text));
                stream.Flush(flushToDisk: true);
            }
            File.Move(temporary, path, overwrite: true);
            replaced = true;
        }
        finally
        {
            if (!replaced)
            {
                DeleteQuietly(temporary);
            }
        }
        storedText = text;
    }

    private string Serialize()
    {
        StringBuilder text = new();
        foreach (string line in preamble)
        {
            text.Append(line).Append("\r\n");
        }
        foreach (Section section in sections)
        {
            text.Append(section.Header).Append("\r\n");
            foreach (Line line in section.Lines)
            {
                if (line.Key != null)
                {
                    text.Append(line.Key).Append('=');
                }
                text.Append(line.Text).Append("\r\n");
            }
        }
        return text.ToString();
    }

    private static bool IsNamed(Section section, string name)
    {
        return string.Equals(section.Name, name, StringComparison.OrdinalIgnoreCase);
    }

    private static bool IsKey(Line line, string key)
    {
        return string.Equals(line.Key, key, StringComparison.OrdinalIgnoreCase);
    }

    private static int FindKey(Section section, string key)
    {
        return section.Lines.FindIndex(line => IsKey(line, key));
    }

    // A value is one line; a line break in it would start a new entry.
    private static string SingleLine(string value)
    {
        return value.ReplaceLineEndings(" ");
    }

    private static void DeleteQuietly(string file)
    {
        try
        {
            File.Delete(file);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
        }
    }
}

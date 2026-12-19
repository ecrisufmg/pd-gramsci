# gr.agent: credits and licenses

## pd-mcp-server

`gr.agent` is based on ideas and conventions of **pd-mcp-server**, by **Jean-Francois Boisvenue**:
<https://github.com/jfboisvenue/pd-mcp-server>, and of its fork maintained at ECrIS/UFMG,
<https://github.com/ecrisufmg/pd-mcp-server>.

What comes from it: describing the patch as a structured graph with a single builder of Pure
Data's file format, the way objects are referred to by identifiers, and the guidance about Pd
given to the model. `gr.agent` is a separate implementation (C++ and Python) and does not need the
server.

pd-mcp-server declares the MIT license (in its `pyproject.toml`, `manifest.json` and README; it
has no separate license file):

> MIT License
>
> Copyright (c) Jean-Francois Boisvenue
>
> Permission is hereby granted, free of charge, to any person obtaining a copy of this software
> and associated documentation files (the "Software"), to deal in the Software without
> restriction, including without limitation the rights to use, copy, modify, merge, publish,
> distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
> Software is furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all copies or
> substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
> BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
> NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
> DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
> OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

## Lucide

The icons of the conversation window are from **Lucide** (<https://lucide.dev>), ISC license,
Copyright (c) Lucide Contributors and, for the icons derived from Feather, Cole Bemis:

> Permission to use, copy, modify, and/or distribute this software for any purpose with or
> without fee is hereby granted, provided that the above copyright notice and this permission
> notice appear in all copies.
>
> THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS
> SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL
> THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY
> DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF
> CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE
> OR PERFORMANCE OF THIS SOFTWARE.

## JSON for Modern C++

The helper `gr_agent_host` includes **nlohmann/json** 3.12.0, MIT license, Copyright (c) 2013-2025
Niels Lohmann (<https://github.com/nlohmann/json>). The full text is in
`src/third_party/nlohmann/LICENSE.MIT`; the conditions are the ones quoted above.

## Microsoft Edge WebView2

On Windows the conversation window uses the WebView2 SDK (`WebView2.h` to build, `WebView2Loader.dll`
next to the externals), Copyright (c) Microsoft Corporation, distributed under the license that comes
with the SDK (BSD style). The browser itself is the WebView2 Runtime installed on the system.

> Copyright (C) Microsoft Corporation. All rights reserved.
>
> Redistribution and use in source and binary forms, with or without
> modification, are permitted provided that the following conditions are
> met:
>
>    * Redistributions of source code must retain the above copyright
> notice, this list of conditions and the following disclaimer.
>    * Redistributions in binary form must reproduce the above
> copyright notice, this list of conditions and the following disclaimer
> in the documentation and/or other materials provided with the
> distribution.
>    * The name of Microsoft Corporation, or the names of its contributors
> may not be used to endorse or promote products derived from this
> software without specific prior written permission.
>
> THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
> "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
> LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
> A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
> OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
> SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
> LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
> DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
> THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
> (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
> OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

## ELSE

`catalog/else.json` condenses the object documentation of **ELSE**, by **Alexandre Torres Porres**
and others (<https://github.com/porres/pd-else>), distributed under the WTFPL, version 2. ELSE
itself is not included: gr.agent only offers its objects when the library is installed.

# Upstream tags no releases of these fonts: 4.0.0 is the newest tag of the
# repository, from before they were added, and new files are pushed to master.
%global commit      10ecc14790612ca8fd164e3f4ffe9c16fc50d5b7
%global shortcommit %{sub %{commit} 1 7}
%global snapdate    20261023

Name:           google-material-symbols-fonts
Version:        4.0.0^%{snapdate}.%{shortcommit}
Release:        %autorelease
Summary:        Google's Material Symbols icon fonts
License:        Apache-2.0
URL:            https://fonts.google.com/icons

%global foundry         Google
%global fontlicense     Apache-2.0
%global fontlicenses    LICENSE
%global fontorg         com.google

%global common_description %{expand:
Material Symbols are Google's current icon fonts, the successor of Material
Icons. Every icon is a glyph with a Unicode code point and a ligature name. The
fonts are variable: fill, weight, grade and optical size can be set.}

%global fontfamily1       Material Symbols Outlined
%global fontsummary1      Google's Material Symbols icon font, outlined style
%global fonts1            MaterialSymbolsOutlined.ttf
%global fontconfs1        %{SOURCE11}
%global fontdescription1  %{expand:%{common_description}

This package contains the outlined style.}

%global fontfamily2       Material Symbols Rounded
%global fontsummary2      Google's Material Symbols icon font, rounded style
%global fonts2            MaterialSymbolsRounded.ttf
%global fontconfs2        %{SOURCE12}
%global fontdescription2  %{expand:%{common_description}

This package contains the rounded style.}

%global fontfamily3       Material Symbols Sharp
%global fontsummary3      Google's Material Symbols icon font, sharp style
%global fonts3            MaterialSymbolsSharp.ttf
%global fontconfs3        %{SOURCE13}
%global fontdescription3  %{expand:%{common_description}

This package contains the sharp style.}

# Single files, because an archive of the repository is several gigabytes. The
# fonts are not built here: Google publishes no sources for them, and only
# variable fonts exist.
%global raw https://github.com/google/material-design-icons/raw/%{commit}
Source0:        %{raw}/LICENSE#/material-design-icons-%{shortcommit}-LICENSE
Source1:        %{raw}/variablefont/MaterialSymbolsOutlined%%5BFILL%%2CGRAD%%2Copsz%%2Cwght%%5D.ttf#/MaterialSymbolsOutlined-%{shortcommit}.ttf
Source2:        %{raw}/variablefont/MaterialSymbolsRounded%%5BFILL%%2CGRAD%%2Copsz%%2Cwght%%5D.ttf#/MaterialSymbolsRounded-%{shortcommit}.ttf
Source3:        %{raw}/variablefont/MaterialSymbolsSharp%%5BFILL%%2CGRAD%%2Copsz%%2Cwght%%5D.ttf#/MaterialSymbolsSharp-%{shortcommit}.ttf
Source11:       65-google-material-symbols-outlined-fonts.conf
Source12:       65-google-material-symbols-rounded-fonts.conf
Source13:       65-google-material-symbols-sharp-fonts.conf

BuildArch:      noarch

%description
%{common_description}

%fontpkg -a

%prep
%setup -q -c -T
cp -p %{SOURCE0} LICENSE
cp -p %{SOURCE1} MaterialSymbolsOutlined.ttf
cp -p %{SOURCE2} MaterialSymbolsRounded.ttf
cp -p %{SOURCE3} MaterialSymbolsSharp.ttf

%build
%fontbuild -a
# fc-scan reports a variable font once without a name, which the macro writes as
# an empty element.
sed -i '/<font><\/font>/d' %{fontorg}.*.metainfo.xml

%install
%fontinstall -a

%check
%fontcheck -a

%fontfiles -a

%changelog
%autochangelog

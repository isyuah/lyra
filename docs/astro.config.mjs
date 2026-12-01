import { defineConfig } from "astro/config";
import starlight from "@astrojs/starlight";
import { repository, siteBase } from "./site.mjs";
import lyraGrammar from "./src/grammars/lyra.mjs";

// GitHub Pages project site: https://isyuah.github.io/lyra/
export default defineConfig({
  site: "https://isyuah.github.io",
  base: siteBase,
  integrations: [
    starlight({
      title: {
        "zh-CN": "Lyra 文档",
        en: "Lyra Docs",
      },
      description:
        "Lyra 是一门使用 LLVM AOT 的编译型语言。这里提供入门教程、语法速查和标准库 API 参考。",
      defaultLocale: "root",
      locales: {
        root: { label: "简体中文", lang: "zh-CN" },
        en: { label: "English", lang: "en" },
      },
      social: [
        {
          icon: "github",
          label: "GitHub",
          href: repository,
        },
      ],
      editLink: {
        baseUrl: `${repository}/edit/main/docs/`,
      },
      tableOfContents: { minHeadingLevel: 2, maxHeadingLevel: 3 },
      customCss: ["./src/styles/custom.css"],
      expressiveCode: {
        shiki: {
          langs: [lyraGrammar],
          langAlias: { output: "txt" },
        },
      },
      sidebar: [
        {
          label: "教程",
          translations: { en: "Tutorial" },
          items: [
            {
              label: "教程总览",
              translations: { en: "Tutorial overview" },
              slug: "guide",
            },
            {
              label: "开始",
              translations: { en: "Getting started" },
              items: [
                {
                  label: "Lyra 是什么",
                  translations: { en: "What is Lyra" },
                  slug: "guide/what-is-lyra",
                },
                {
                  label: "第一个项目",
                  translations: { en: "Your first project" },
                  slug: "guide/first-project",
                },
              ],
            },
            {
              label: "语言基础",
              translations: { en: "Language basics" },
              items: [
                {
                  label: "表达式、值与控制流",
                  translations: { en: "Expressions, values, and control flow" },
                  slug: "guide/values-and-control-flow",
                },
                {
                  label: "数据建模",
                  translations: { en: "Data modeling" },
                  slug: "guide/data-modeling",
                },
                {
                  label: "函数、闭包与集合",
                  translations: { en: "Functions, closures, and collections" },
                  slug: "guide/functions-closures-collections",
                },
              ],
            },
            {
              label: "语言能力",
              translations: { en: "Language capabilities" },
              items: [
                {
                  label: "泛型、接口与转换",
                  translations: { en: "Generics, interfaces, and conversions" },
                  slug: "guide/generics-interfaces",
                },
                {
                  label: "错误与资源",
                  translations: { en: "Errors and resources" },
                  slug: "guide/errors-resources",
                },
                {
                  label: "异步与并发",
                  translations: { en: "Async and concurrency" },
                  slug: "guide/async-concurrency",
                },
              ],
            },
            {
              label: "工程与边界",
              translations: { en: "Engineering and boundaries" },
              items: [
                {
                  label: "模块、包与测试",
                  translations: { en: "Modules, packages, and tests" },
                  slug: "guide/modules-packages-testing",
                },
                {
                  label: "元编程与外部边界",
                  translations: { en: "Metaprogramming and FFI" },
                  slug: "guide/metaprogramming-ffi",
                },
              ],
            },
            {
              label: "实战",
              translations: { en: "Capstones" },
              items: [
                {
                  label: "JSONL 统计 CLI",
                  translations: { en: "JSONL stats CLI" },
                  slug: "guide/jsonlines-cli",
                },
                {
                  label: "HTTP 用户服务",
                  translations: { en: "HTTP user service" },
                  slug: "guide/http-service",
                },
              ],
            },
          ],
        },
        {
          label: "使用手册",
          translations: { en: "User manual" },
          items: [
            {
              label: "工具链",
              translations: { en: "Toolchain" },
              items: [
                {
                  label: "安装与升级 SDK",
                  translations: { en: "Install and upgrade the SDK" },
                  slug: "manual/install",
                },
                {
                  label: "命令行参考",
                  translations: { en: "Command-line reference" },
                  slug: "manual/cli",
                },
                {
                  label: "lyra.json 清单",
                  translations: { en: "The lyra.json manifest" },
                  slug: "manual/manifest",
                },
              ],
            },
            {
              label: "开发环境",
              translations: { en: "Development environment" },
              items: [
                {
                  label: "编辑器与语言服务",
                  translations: { en: "Editors and language service" },
                  slug: "manual/editor",
                },
                {
                  label: "诊断与错误码",
                  translations: { en: "Diagnostics and error codes" },
                  slug: "manual/diagnostics",
                },
              ],
            },
            {
              label: "交付",
              translations: { en: "Delivery" },
              items: [
                {
                  label: "部署与发布",
                  translations: { en: "Deployment and publishing" },
                  slug: "manual/deployment",
                },
              ],
            },
          ],
        },
        {
          label: "标准库指南",
          translations: { en: "Standard library guide" },
          items: [
            {
              label: "标准库地图",
              translations: { en: "Standard library map" },
              slug: "stdlib",
            },
            {
              label: "数据库访问",
              translations: { en: "Database access" },
              slug: "stdlib/sql",
            },
            {
              label: "网络与协议",
              translations: { en: "Networking and protocols" },
              slug: "stdlib/networking",
            },
            {
              label: "HTTP 进阶",
              translations: { en: "Advanced HTTP" },
              slug: "stdlib/http-advanced",
            },
            {
              label: "数据格式与压缩",
              translations: { en: "Data formats and compression" },
              slug: "stdlib/data-formats",
            },
            {
              label: "时间与 IO 流",
              translations: { en: "Time and IO streams" },
              slug: "stdlib/time-io",
            },
            {
              label: "安全与标识符",
              translations: { en: "Security and identifiers" },
              slug: "stdlib/security",
            },
          ],
        },
        {
          label: "语言与 API 参考",
          translations: { en: "Language and API reference" },
          items: [
            {
              label: "语言结构速查",
              translations: { en: "Language reference" },
              slug: "guide/language-reference",
            },
            { slug: "reference" },
            { slug: "reference/syntax" },
            {
              label: "编译器内置",
              translations: { en: "Compiler built-ins" },
              collapsed: true,
              items: [
                { slug: "reference/builtins" },
                { autogenerate: { directory: "reference/builtins/types" } },
              ],
            },
            {
              label: "标准库",
              translations: { en: "Standard library" },
              collapsed: true,
              items: [{ autogenerate: { directory: "reference/std" } }],
            },
          ],
        },
        {
          label: "项目与设计",
          translations: { en: "Project and design" },
          items: [
            {
              label: "术语表",
              translations: { en: "Glossary" },
              slug: "about/glossary",
            },
            {
              label: "版本与平台限制",
              translations: { en: "Version and platform limits" },
              slug: "about/limitations",
            },
            {
              label: "设计与实现入口",
              translations: { en: "Design and implementation" },
              slug: "about/design",
            },
            {
              label: "示例索引",
              translations: { en: "Example index" },
              slug: "about/examples",
            },
          ],
        },
        {
          label: "示例与源码",
          translations: { en: "Examples and source" },
          items: [
            {
              label: "仓库示例",
              translations: { en: "Repository examples" },
              link: `${repository}/tree/main/examples`,
            },
          ],
        },
      ],
    }),
  ],
});

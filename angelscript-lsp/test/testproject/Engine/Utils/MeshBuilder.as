shared class MeshBuilder
{
    MeshBuilder()
    {
    }

    
    MeshBuilder(array<Vertex3D>@ vertices, array<uint16>@ indices, Material&in material)
    {
        @m_vertices = vertices;
        @m_indices = indices;
        m_material = material;
    }
    

    array<Vertex3D>@ getVertices()
    {
        return m_vertices;
    }

    array<uint16>@ getIndices()
    {
        return m_indices;
    }

    Material& getMaterial()
    {
        return m_material;
    }

    const Material& getMaterial() const
    {
        return m_material;
    }

    uint getVertexCount() const
    {
        return m_vertices.length();
    }

    uint getIndexCount() const
    {
        return m_indices.length();
    }

    vector3df getVertexPos(uint index) const
    {
        return m_vertices[index].Position;
    }

    vector3df getVertexNormal(uint index) const
    {
        return m_vertices[index].Normal;
    }

    vector2df getVertexUV(uint index) const
    {
        return m_vertices[index].TCoord;
    }


    void append(Span<Vertex3D>@ vertices, int numVertices, Span<uint16>@ indices, int numIndices)
    {
        const int curSize = m_vertices.length();

        m_vertices.resize(curSize + numVertices);
        m_indices.resize(m_indices.length() + numIndices);

        for (int i = 0; i < numVertices; i++)
        {
            m_vertices.insertLast(vertices[i]);
        }
        for (int i = 0; i < numIndices; i++)
        {
            m_indices.insertLast(indices[i]);
        }
    }

    void erase(int firstVertexToErase, int numVertices, int firstIndexToErase, int numIndices)
    {
        for (int i = 0; i < numIndices; i++)
        {
            m_indices.removeAt(firstIndexToErase);
        }
        for (int i = 0; i < numVertices; i++)
        {
            m_vertices.removeAt(firstVertexToErase);
        }
    }

    ScriptedMesh@ getScriptedMesh()
    {
        auto@ mesh = ScriptedMesh();

        VideoDriver@ driver = GetVideoDriver();
        if (driver !is null)
        {
            if (m_vertices !is null)
            {
                @mesh.vertexBuffer = driver.CreateVertexBuffer();
                mesh.vertexBuffer.BufferData(m_vertices);
            }
            if (m_indices !is null)
            {
                @mesh.indexBuffer = driver.CreateIndexBuffer();
                mesh.indexBuffer.BufferData(m_indices);
            }
        }
        mesh.material = m_material;

        return mesh;
    }

    private array<Vertex3D>@ m_vertices;
    private array<uint16>@ m_indices;
    private Material m_material;
}